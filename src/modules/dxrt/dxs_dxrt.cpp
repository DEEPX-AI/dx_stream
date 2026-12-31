#include <dxrt_v2/dxrt_v2_c_runtime_api.h>
#include <dxrt_v2/dxrt_v2_c_context_api.h>
#include <dxrt_v2/dxrt_v2_c_session_api.h>
#include <gmodule.h>
#include <gst/gst.h>
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include "dxs_module.h"
#include "dxs_hang.h"
#include "dxs_infer_ops.h"
#include "dxs_sync.h"

#define POOL 8 /* most requests per device; fewer when the session holds fewer */
#define MAX_DEV 16
#define MAX_OUT 16
/* acquire_input waits this long for a request, submit for a completion when BUSY; then
 * DXS_ERR_AGAIN */
#define WAIT_MS 100
#define N_KINDS 2 /* DXS_IN_ADDR, DXS_IN_FD */
static_assert(POOL * MAX_DEV <= 256, "the token holds the slot index in 8 bits");

GST_DEBUG_CATEGORY_STATIC(dxs_dxrt_debug);
#define GST_CAT_DEFAULT dxs_dxrt_debug

struct Dev {
    dxs_infer_t *h;
    uint32_t id;
    dxrt_v2_context_t *ctx;
    dxrt_v2_session_t *sess;
    uint32_t busy; /* slots not free */
    dxs_hang_t hang;
};

/* One request: input + output tensors, token = gen << 8 | index. RETIRED: its device hung,
 * never used again */
enum SlotState { SLOT_FREE, SLOT_ACQUIRED, SLOT_SUBMITTED, SLOT_DONE, SLOT_RETIRED };

struct Slot {
    dxrt_v2_tensor_t in_t, out_t[MAX_OUT];
    dxs_out_view_t views[MAX_OUT];
    SlotState state;
    uint32_t gen;
    uint64_t seq;
    gint64 t_put; /* SUBMITTED: put on the device */
    dxs_path_t *path;
    Dev *dev;
};

/* A context and session per device, up to POOL requests each, the least busy one takes a request.
 * The pool is shared by both kinds (FD tensors have a CPU address too); a path per kind
 * only so dxs_in_buf_t.kind is the kind the caller opened. */
struct dxs_path {
    dxs_infer_t *h;
    uint32_t kind;
    uint32_t refs;
    uint32_t out; /* tokens of this path not released */
};

struct dxs_infer {
    dxs_infer_event_cb cb;
    void *user;
    GstObject *log;
    std::unique_ptr<uint8_t[]> model;
    uint32_t n_dev;
    Dev dev[MAX_DEV];
    dxs_tensor_desc_t in_desc, out_desc[MAX_OUT];
    dxs_model_info_t info;
    uint32_t n_slot;
    Slot slots[POOL * MAX_DEV];
    dxs_path paths[N_KINDS];
    dxs::Mutex lock;
    dxs::Cond cond; /* completions, freed slots, stop */
    uint64_t completions;
    GThread *watch;
    bool stop;      /* the watch thread quits */
    bool abandoned; /* a device hung: h leaks at unload and every later callback is dropped */
};

static const char *code_name(int r)
{
    switch (r) {
    case DXRT_V2_OK: return "OK";
    case DXRT_V2_ERR_INVALID_PARAM: return "INVALID_PARAM";
    case DXRT_V2_ERR_INVALID_MODEL: return "INVALID_MODEL";
    case DXRT_V2_ERR_INVALID_IO: return "INVALID_IO";
    case DXRT_V2_ERR_INVALID_HANDLE: return "INVALID_HANDLE";
    case DXRT_V2_ERR_INVALID_STATE: return "INVALID_STATE";
    case DXRT_V2_ERR_OUT_OF_MEMORY: return "OUT_OF_MEMORY";
    case DXRT_V2_ERR_TIMEOUT: return "TIMEOUT";
    case DXRT_V2_ERR_GENERAL: return "GENERAL";
    case DXRT_V2_ERR_UNSUPPORTED: return "UNSUPPORTED";
    case DXRT_V2_ERR_DEVICE: return "DEVICE";
    case DXRT_V2_ERR_NOT_IMPLEMENTED: return "NOT_IMPLEMENTED";
    case DXRT_V2_ERR_BUSY: return "BUSY";
    default: return "UNKNOWN";
    }
}

static int map_code(int r)
{
    switch (r) {
    case DXRT_V2_OK: return DXS_OK;
    case DXRT_V2_ERR_INVALID_PARAM:
    case DXRT_V2_ERR_INVALID_HANDLE:
    case DXRT_V2_ERR_INVALID_STATE: return DXS_ERR_INVALID;
    case DXRT_V2_ERR_INVALID_MODEL:
    case DXRT_V2_ERR_INVALID_IO:
    case DXRT_V2_ERR_UNSUPPORTED:
    case DXRT_V2_ERR_NOT_IMPLEMENTED: return DXS_ERR_FORMAT;
    case DXRT_V2_ERR_OUT_OF_MEMORY: return DXS_ERR_NO_MEMORY;
    case DXRT_V2_ERR_TIMEOUT: return DXS_ERR_TIMEOUT;
    case DXRT_V2_ERR_DEVICE: return DXS_ERR_DEVICE;
    default: return DXS_ERR_FAILED;
    }
}

static int fail(char *msg, int st, const char *what)
{
    std::snprintf(msg, DXS_MSG_LEN, "dxrt: %s", what);
    return st;
}

static int fail_rt(char *msg, const char *what, int r)
{
    std::snprintf(msg, DXS_MSG_LEN, "dxrt: %s failed (%d %s)", what, r, code_name(r));
    return map_code(r);
}

static Slot *find_slot(dxs_infer_t *h, dxs_path_t *p, uint64_t token, SlotState state)
{
    uint32_t i = static_cast<uint32_t>(token & 0xff);
    if (i >= h->n_slot)
        return nullptr;
    Slot *s = &h->slots[i];
    if (s->state != state || s->gen != static_cast<uint32_t>(token >> 8) || s->path != p)
        return nullptr;
    return s;
}

static void free_slot(dxs_infer_t *h, Slot *s)
{
    s->state = SLOT_FREE;
    s->dev->busy--;
    s->path->out--;
    s->path = nullptr;
    h->cond.notify_all();
}

static void on_status(dxrt_v2_session_t *sess, uint64_t const seq,
                      dxrt_v2_session_status_evt_t const evt, void *user) noexcept
{
    (void)sess;
    Dev *dev = static_cast<Dev *>(user);
    dxs_infer_t *h = dev->h;
    if (evt != SESSION_STATUS_EVT_COMPLETED && evt != SESSION_STATUS_EVT_ERROR)
        return;
    /* cb runs under the lock, so once unload() abandons h no callback is inside the element
     * and none reaches it later */
    std::lock_guard<dxs::Mutex> lock(h->lock);
    if (h->abandoned)
        return;
    Slot *s = nullptr;
    for (uint32_t i = 0; i < h->n_slot; i++)
        if (h->slots[i].dev == dev && h->slots[i].state == SLOT_SUBMITTED && h->slots[i].seq == seq)
            s = &h->slots[i];
    if (!s)
        return; /* retired */
    s->state = SLOT_DONE;
    if (evt == SESSION_STATUS_EVT_COMPLETED)
        dxs_hang_done(&dev->hang, s->t_put, g_get_monotonic_time());
    GST_TRACE_OBJECT(h->log, "inference %s seq=%" G_GUINT64_FORMAT " device=%u",
                     evt == SESSION_STATUS_EVT_COMPLETED ? "done" : "failed", seq, dev->id);
    if (evt == SESSION_STATUS_EVT_COMPLETED) {
        h->cb(h->user, DXS_INFER_DONE, seq, s->views, DXS_OK, nullptr);
    } else {
        char msg[DXS_MSG_LEN];
        std::snprintf(msg, sizeof msg, "dxrt: inference seq %llu failed (SESSION_STATUS_EVT_ERROR)",
                      static_cast<unsigned long long>(seq));
        h->cb(h->user, DXS_INFER_ERROR, seq, nullptr, DXS_ERR_DEVICE, msg);
    }
    /* the path was closed meanwhile: nobody releases this one */
    if (s->path->refs == 0)
        free_slot(h, s);
    h->completions++;
    h->cond.notify_all();
}

/* every WAIT_MS: a device hung ends its submitted requests with DXS_ERR_TIMEOUT */
static gpointer watch(gpointer data) noexcept
{
    dxs_infer_t *h = static_cast<dxs_infer_t *>(data);
    std::unique_lock<dxs::Mutex> lock(h->lock);
    while (!h->cond.wait_until(lock, dxs::deadline_ms(DXS_HANG_TICK_MS), [h] { return h->stop; })) {
        const gint64 now = g_get_monotonic_time();
        for (uint32_t d = 0; d < h->n_dev; d++) {
            Dev *dev = &h->dev[d];
            gint64 oldest = 0;
            for (uint32_t i = 0; i < h->n_slot; i++) {
                const Slot &s = h->slots[i];
                if (s.dev == dev && s.state == SLOT_SUBMITTED && (!oldest || s.t_put < oldest))
                    oldest = s.t_put;
            }
            char msg[DXS_MSG_LEN];
            if (!dxs_hang_check(&dev->hang, oldest, now, "dxrt", static_cast<int>(dev->id), msg))
                continue;
            GST_WARNING_OBJECT(h->log, "hang: %s, its requests fail and their buffers are not reused", msg);
            for (uint32_t i = 0; i < h->n_slot; i++) {
                Slot &s = h->slots[i];
                if (s.dev != dev || s.state != SLOT_SUBMITTED)
                    continue;
                s.state = SLOT_RETIRED;
                h->cb(h->user, DXS_INFER_ERROR, s.seq, nullptr, DXS_ERR_TIMEOUT, msg);
            }
            h->cond.notify_all();
        }
    }
    return nullptr;
}

static dxs_dtype_t map_dtype(dxrt_v2_tensor_dtype_t t)
{
    switch (t) {
    case DXRT_V2_TENSOR_DTYPE_FP32: return DXS_DTYPE_F32;
    case DXRT_V2_TENSOR_DTYPE_FP16: return DXS_DTYPE_F16;
    case DXRT_V2_TENSOR_DTYPE_INT64: return DXS_DTYPE_I64;
    case DXRT_V2_TENSOR_DTYPE_INT32: return DXS_DTYPE_I32;
    case DXRT_V2_TENSOR_DTYPE_INT16: return DXS_DTYPE_I16;
    case DXRT_V2_TENSOR_DTYPE_INT8: return DXS_DTYPE_I8;
    case DXRT_V2_TENSOR_DTYPE_UINT64: return DXS_DTYPE_U64;
    case DXRT_V2_TENSOR_DTYPE_UINT32: return DXS_DTYPE_U32;
    case DXRT_V2_TENSOR_DTYPE_UINT16: return DXS_DTYPE_U16;
    case DXRT_V2_TENSOR_DTYPE_UINT8: return DXS_DTYPE_U8;
    default: return DXS_DTYPE_NONE;
    }
}

static int make_desc(dxs_tensor_desc_t *d, const dxrt_v2_tensor_meta_t *m, char *msg)
{
    std::memset(d, 0, sizeof *d);
    d->name = m->name;
    d->dtype = map_dtype(m->dtype);
    if (d->dtype == DXS_DTYPE_NONE) {
        std::snprintf(msg, DXS_MSG_LEN, "dxrt: tensor %s has unsupported dtype %d", m->name,
                      static_cast<int>(m->dtype));
        return DXS_ERR_FORMAT;
    }
    d->rank = m->nbdim < DXS_TENSOR_MAX_RANK ? m->nbdim : DXS_TENSOR_MAX_RANK;
    std::memcpy(d->dims, m->dims, d->rank * sizeof d->dims[0]);
    std::memcpy(d->strides, m->strides, d->rank * sizeof d->strides[0]);
    d->elem_size = static_cast<uint32_t>(m->element_byte_size);
    d->storage = static_cast<size_t>(m->total_storage_bytes);
    return DXS_OK;
}

static int alloc_tensor(Dev *d, dxrt_v2_tensor_t *t, const dxrt_v2_tensor_meta_t *m, char *msg)
{
    std::memset(t, 0, sizeof *t);
    int r = dxrt_v2_session_allocate_tensor(d->sess, t, m);
    return r ? fail_rt(msg, "session_allocate_tensor", r) : DXS_OK;
}

static void dxrt_unload(dxs_infer_t *h) noexcept;

namespace {

/* replaces "goto err": closes the partially opened handle on early return */
struct InferClose {
    void operator()(dxs_infer_t *h) const noexcept { dxrt_unload(h); }
};

} // namespace

static std::unique_ptr<uint8_t[]> read_file(const char *path, long *len)
{
    std::FILE *f = std::fopen(path, "rb");
    std::unique_ptr<uint8_t[]> buf;
    if (!f)
        return nullptr;
    if (std::fseek(f, 0, SEEK_END) == 0 && (*len = std::ftell(f)) > 0 &&
        std::fseek(f, 0, SEEK_SET) == 0) {
        /* nothrow: allocation failure reports "cannot read model" like malloc did */
        buf.reset(new (std::nothrow) uint8_t[static_cast<size_t>(*len)]);
        if (buf && std::fread(buf.get(), 1, static_cast<size_t>(*len), f) !=
                       static_cast<size_t>(*len))
            buf.reset();
    }
    std::fclose(f);
    return buf;
}

static int dxrt_load(const char *path, int32_t device, dxs_infer_event_cb cb, void *user,
                     GstObject *log, dxs_infer_t **out, char msg[DXS_MSG_LEN]) noexcept
{
    static dxrt_v2_runtime_t *rt;
    static std::mutex rt_lock;
    long len = 0;
    int st;

    *out = nullptr;
    GST_DEBUG_OBJECT(log, "load path=%s device=%d", path ? path : "", device);
    std::unique_ptr<uint8_t[]> model = path ? read_file(path, &len) : nullptr;
    if (!model) {
        std::snprintf(msg, DXS_MSG_LEN, "dxrt: cannot read model %s", path ? path : "(null)");
        return DXS_ERR_NOT_FOUND;
    }
    dxrt_v2_runtime_t *r;
    {
        std::lock_guard<std::mutex> lock(rt_lock);
        if (!rt)
            rt = dxrt_v2_runtime_load(nullptr);
        r = rt;
    }
    if (!r)
        return fail(msg, DXS_ERR_DEVICE, "runtime_load failed");
    const dxrt_v2_device_capacities_t *caps = dxrt_v2_runtime_query_devices(r);
    const uint32_t n_caps = caps ? std::min<uint32_t>(caps->number_of_devices, MAX_DEV) : 0;
    if (!n_caps)
        return fail(msg, DXS_ERR_DEVICE, "no device");

    /* () zero-initializes the C members, like calloc */
    std::unique_ptr<dxs_infer_t, InferClose> h(new dxs_infer());
    h->cb = cb;
    h->user = user;
    h->log = log;
    h->model = std::move(model);
    for (uint32_t i = 0; i < n_caps; i++) {
        const uint32_t id = caps->device_descs[i].device_id;
        if (device < 0 || id == static_cast<uint32_t>(device))
            h->dev[h->n_dev++] = Dev{ h.get(), id, nullptr, nullptr, 0, {} };
    }
    if (!h->n_dev) {
        std::snprintf(msg, DXS_MSG_LEN, "dxrt: device %d not present (%u devices)", device,
                      n_caps);
        return DXS_ERR_NOT_FOUND;
    }

    dxrt_v2_dxnn_context_t d = {};
    d.model_name = path;
    d.model_type = DXRT_V2_MODEL_TYPE_VISION;
    d.model_content = h->model.get();
    d.model_length = static_cast<uint64_t>(len);
    for (uint32_t i = 0; i < h->n_dev; i++) {
        dxrt_v2_parallelism_configure_t p = {};
        p.policy = DXRT_V2_PARALLELISM_NONE;
        p.number_of_parallel_devices = 1;
        p.parallel_device_ids[0] = h->dev[i].id;
        h->dev[i].ctx = dxrt_v2_context_create(r, &d, &p);
        if (!h->dev[i].ctx) {
            std::snprintf(msg, DXS_MSG_LEN, "dxrt: context_create failed (device %u)",
                          h->dev[i].id);
            return DXS_ERR_FAILED;
        }
    }

    dxrt_v2_context_t *ctx = h->dev[0].ctx;
    uint32_t cnt = dxrt_v2_context_get_io_tensor_count(ctx), n_in = 0, n_out = 0;
    const dxrt_v2_tensor_meta_t *in_m = nullptr, *out_m[MAX_OUT];
    for (uint32_t i = 0; i < cnt; i++) {
        const dxrt_v2_tensor_meta_t *m = dxrt_v2_context_get_io_tensor_meta(ctx, i);
        if (m->io == DXRT_V2_TENSOR_IO_INPUT) {
            in_m = m;
            n_in++;
        } else if (n_out++ < MAX_OUT) {
            out_m[n_out - 1] = m;
        }
    }
    if (n_in != 1 || n_out == 0 || n_out > MAX_OUT) {
        std::snprintf(msg, DXS_MSG_LEN,
                      "dxrt: model has %u inputs, %u outputs (need 1 input, 1..%d outputs)", n_in,
                      n_out, MAX_OUT);
        return DXS_ERR_FORMAT;
    }
    if ((st = make_desc(&h->in_desc, in_m, msg)))
        return st;
    for (uint32_t k = 0; k < n_out; k++)
        if ((st = make_desc(&h->out_desc[k], out_m[k], msg)))
            return st;
    h->info = dxs_model_info_t{ 1, &h->in_desc, n_out, h->out_desc, 0 };

    bool fds = true;
    for (uint32_t i = 0; i < h->n_dev; i++) {
        Dev *dv = &h->dev[i];
        dxrt_v2_session_callback_config_t cc = {};
        cc.userarg = dv;
        cc.status_callback = on_status;
        dxrt_v2_session_config_t sc = {};
        dv->sess = dxrt_v2_session_create(dv->ctx, &cc, &sc);
        if (!dv->sess) {
            std::snprintf(msg, DXS_MSG_LEN, "dxrt: session_create failed (device %u)", dv->id);
            return DXS_ERR_FAILED;
        }
        /* no more requests than the session holds: the rest would only get BUSY */
        dxrt_v2_session_queue_status_t q = {};
        if (int r = dxrt_v2_session_query_queue_status(dv->sess, &q))
            return fail_rt(msg, "session_query_queue_status", r);
        for (uint32_t k = 0; k < std::min<uint32_t>(q.capacity, POOL); k++)
            h->slots[h->n_slot++].dev = dv;
    }
    for (uint32_t i = 0; i < h->n_slot; i++) {
        Slot &sl = h->slots[i];
        if ((st = alloc_tensor(sl.dev, &sl.in_t, in_m, msg)))
            return st;
        fds = fds && sl.in_t.buffer.handle >= 0;
        for (uint32_t k = 0; k < n_out; k++) {
            if ((st = alloc_tensor(sl.dev, &sl.out_t[k], out_m[k], msg)))
                return st;
            sl.views[k] = dxs_out_view_t{ sl.out_t[k].buffer.data,
                                          std::min(h->out_desc[k].storage,
                                                   static_cast<size_t>(sl.out_t[k].buffer.length)) };
        }
    }
    /* allocated inputs are dmabufs: FD and ADDR take the same tensors */
    h->info.in_kinds = DXS_IN_BIT(DXS_IN_ADDR) | (fds ? DXS_IN_BIT(DXS_IN_FD) : 0);
    for (uint32_t k = 0; k < N_KINDS; k++)
        h->paths[k] = dxs_path{ h.get(), k, 0, 0 };
    for (uint32_t i = 0; i < h->n_dev; i++)
        dxs_hang_init(&h->dev[i].hang);
    h->watch = g_thread_try_new("dxs-dxrt-watch", watch, h.get(), nullptr);
    if (!h->watch)
        return fail(msg, DXS_ERR_FAILED, "cannot start the device watch thread");
    GST_DEBUG_OBJECT(log, "loaded bytes=%ld outputs=%u devices=%u requests=%u fd=%d", len, n_out,
                     h->n_dev, h->n_slot, fds);
    *out = h.release();
    return DXS_OK;
}

static const dxs_model_info_t *dxrt_info(dxs_infer_t *h) noexcept { return &h->info; }

static int dxrt_open_path(dxs_infer_t *h, uint32_t kind, const dxs_path_spec_t *spec,
                          dxs_path_t **path, uint32_t *depth, char msg[DXS_MSG_LEN]) noexcept
{
    *path = nullptr;
    if (kind >= N_KINDS || !(h->info.in_kinds & DXS_IN_BIT(kind))) {
        std::snprintf(msg, DXS_MSG_LEN, "dxrt: input kind %u not taken", kind);
        return DXS_ERR_FORMAT;
    }
    if (spec && spec->size)
        return fail(msg, DXS_ERR_FORMAT, "path spec not taken");
    std::lock_guard<dxs::Mutex> lock(h->lock);
    h->paths[kind].refs++;
    *path = &h->paths[kind];
    *depth = h->n_slot;
    GST_DEBUG_OBJECT(h->log, "open path kind=%u refs=%u depth=%u", kind, h->paths[kind].refs,
                     h->n_slot);
    return DXS_OK;
}

/* At depth on this path: DXS_ERR_FAILED. Below depth while the other kind holds the pool:
 * DXS_ERR_AGAIN after a short wait. */
static int dxrt_acquire_input(dxs_path_t *p, dxs_in_buf_t *buf, char msg[DXS_MSG_LEN]) noexcept
{
    dxs_infer_t *h = p->h;
    std::unique_lock<dxs::Mutex> lock(h->lock);
    if (p->out >= h->n_slot)
        return fail(msg, DXS_ERR_FAILED, "acquire_input: all requests of the path are out");
    Slot *s = nullptr;
    bool live = false;
    auto pick = [h, &s, &live] {
        live = false;
        for (uint32_t i = 0; i < h->n_slot; i++) {
            Slot &c = h->slots[i];
            if (c.dev->hang.hung)
                continue;
            live = true;
            if (c.state == SLOT_FREE && (!s || c.dev->busy < s->dev->busy))
                s = &c;
        }
        return s != nullptr || !live;
    };
    if (!h->cond.wait_until(lock, dxs::deadline_ms(WAIT_MS), pick))
        return fail(msg, DXS_ERR_AGAIN, "acquire_input: every request is out");
    if (!s)
        return fail(msg, DXS_ERR_DEVICE, "acquire_input: every device stopped responding");
    s->state = SLOT_ACQUIRED;
    s->dev->busy++;
    s->gen = (s->gen + 1) & 0xffffff;
    if (!s->gen)
        s->gen = 1;
    s->path = p;
    p->out++;
    std::memset(buf, 0, sizeof *buf);
    buf->token = static_cast<uint64_t>(s->gen) << 8 | static_cast<uint64_t>(s - h->slots);
    buf->kind = p->kind;
    buf->data = s->in_t.buffer.data;
    buf->fd = p->kind == DXS_IN_FD ? static_cast<int>(s->in_t.buffer.handle) : -1;
    buf->offset = 0;
    buf->size = s->in_t.buffer.length;
    GST_TRACE_OBJECT(h->log, "acquire token=%#" G_GINT64_MODIFIER "x device=%u busy=%u", buf->token,
                     s->dev->id, s->dev->busy);
    return DXS_OK;
}

static void dxrt_cancel_input(dxs_path_t *p, uint64_t token) noexcept
{
    std::lock_guard<dxs::Mutex> lock(p->h->lock);
    GST_TRACE_OBJECT(p->h->log, "cancel token=%#" G_GINT64_MODIFIER "x", token);
    if (Slot *s = find_slot(p->h, p, token, SLOT_ACQUIRED))
        free_slot(p->h, s);
}

/* DX-RT frees a request slot just after the completion callback and logs every BUSY at ERROR */
static void wait_available(dxrt_v2_session_t *sess)
{
    /* polled: DX-RT has no event for a freed slot */
    const gint64 end = g_get_monotonic_time() + WAIT_MS * 1000;
    dxrt_v2_session_queue_status_t q = {};
    while (dxrt_v2_session_query_queue_status(sess, &q) == DXRT_V2_OK && !q.available &&
           g_get_monotonic_time() < end)
        g_usleep(100);
}

static int dxrt_submit(dxs_path_t *p, uint64_t token, uint64_t seq,
                       char msg[DXS_MSG_LEN]) noexcept
{
    dxs_infer_t *h = p->h;
    std::unique_lock<dxs::Mutex> lock(h->lock);
    Slot *s = find_slot(h, p, token, SLOT_ACQUIRED);
    if (!s)
        return fail(msg, DXS_ERR_INVALID, "submit: token not acquired");
    dxrt_v2_session_tensorset_t is = { 1, &s->in_t };
    dxrt_v2_session_tensorset_t os = { h->info.num_outputs, s->out_t };
    /* the slot is ACQUIRED: only this caller touches it */
    lock.unlock();
    wait_available(s->dev->sess);
    lock.lock();
    /* BUSY does not consume seq: one retry after the next completion or WAIT_MS */
    for (int tries = 0;; tries++) {
        if (s->dev->hang.hung) {
            std::snprintf(msg, DXS_MSG_LEN, "dxrt: device %u stopped responding", s->dev->id);
            return DXS_ERR_DEVICE;
        }
        /* the callback may come before inference returns */
        s->state = SLOT_SUBMITTED;
        s->seq = seq;
        s->t_put = g_get_monotonic_time();
        const uint64_t seen = h->completions;
        lock.unlock();
        int r = dxrt_v2_session_inference(s->dev->sess, seq, &is, &os);
        lock.lock();
        if (r == DXRT_V2_OK) {
            GST_TRACE_OBJECT(h->log, "submit seq=%" G_GUINT64_FORMAT " device=%u", seq,
                             s->dev->id);
            return DXS_OK;
        }
        s->state = SLOT_ACQUIRED;
        if (r != DXRT_V2_ERR_BUSY)
            return fail_rt(msg, "session_inference", r);
        if (tries)
            return fail(msg, DXS_ERR_AGAIN, "session_inference BUSY");
        GST_TRACE_OBJECT(h->log, "submit busy, retrying seq=%" G_GUINT64_FORMAT " device=%u", seq,
                         s->dev->id);
        h->cond.wait_until(lock, dxs::deadline_ms(WAIT_MS),
                           [h, seen] { return h->completions != seen; });
    }
}

static void dxrt_release_output(dxs_path_t *p, uint64_t token) noexcept
{
    std::lock_guard<dxs::Mutex> lock(p->h->lock);
    GST_TRACE_OBJECT(p->h->log, "release token=%#" G_GINT64_MODIFIER "x", token);
    if (Slot *s = find_slot(p->h, p, token, SLOT_DONE)) {
        free_slot(p->h, s);
    } else if ((s = find_slot(p->h, p, token, SLOT_RETIRED))) {
        /* kept out of the pool for good; only the path's count goes back */
        s->gen = 0;
        p->out--;
    }
}

static void dxrt_close_path(dxs_path_t *p) noexcept
{
    dxs_infer_t *h = p->h;
    std::lock_guard<dxs::Mutex> lock(h->lock);
    GST_DEBUG_OBJECT(h->log, "close path kind=%u refs=%u out=%u", p->kind, p->refs, p->out);
    if (!p->refs || --p->refs)
        return;
    /* tokens left by callers: back to the pool, in-flight ones when they finish */
    for (uint32_t i = 0; i < h->n_slot; i++) {
        Slot &s = h->slots[i];
        if (s.path == p && (s.state == SLOT_ACQUIRED || s.state == SLOT_DONE))
            free_slot(h, &s);
    }
}

static void dxrt_unload(dxs_infer_t *h) noexcept
{
    {
        std::unique_lock<dxs::Mutex> lock(h->lock);
        gint64 x = 0;
        for (uint32_t i = 0; i < h->n_dev; i++)
            if (!h->dev[i].hang.hung)
                x = std::max(x, dxs_hang_x(&h->dev[i].hang));
        GST_DEBUG_OBJECT(h->log, "unload, waiting %" G_GINT64_FORMAT " ms at most", x / 1000);
        auto drained = [h] {
            for (uint32_t i = 0; i < h->n_slot; i++)
                if (h->slots[i].state == SLOT_SUBMITTED)
                    return false;
            return true;
        };
        /* a device that hangs meanwhile has its requests ended by the watch thread */
        const bool ok = h->cond.wait_until(lock, dxs::deadline_ms(x / 1000 + DXS_HANG_TICK_MS),
                                           drained);
        h->stop = true;
        h->cond.notify_all();
        lock.unlock();
        if (h->watch) /* NULL when load failed */
            g_thread_join(h->watch);
        lock.lock();
        uint32_t out = 0;
        for (uint32_t i = 0; i < h->n_slot; i++)
            out += h->slots[i].state == SLOT_SUBMITTED || h->slots[i].state == SLOT_RETIRED;
        if (!ok || out) {
            /* the runtime may still call back into h or write the buffers: leak it */
            GST_WARNING_OBJECT(h->log, "unload: a device stopped responding, leaking the session "
                               "(%u requests out)", out);
            h->abandoned = true;
            return;
        }
    }
    for (uint32_t i = 0; i < h->n_slot; i++) {
        Slot &s = h->slots[i];
        if (s.in_t.buffer.data)
            dxrt_v2_session_release_tensor(s.dev->sess, &s.in_t);
        for (uint32_t k = 0; k < h->info.num_outputs; k++)
            if (s.out_t[k].buffer.data)
                dxrt_v2_session_release_tensor(s.dev->sess, &s.out_t[k]);
    }
    for (uint32_t i = 0; i < h->n_dev; i++) {
        if (h->dev[i].sess)
            dxrt_v2_session_destroy(h->dev[i].sess);
        if (h->dev[i].ctx)
            dxrt_v2_context_destroy(h->dev[i].ctx);
    }
    delete h;
}

static const dxs_infer_ops_t ops = {
    dxrt_load,     dxrt_info,           dxrt_open_path,  dxrt_acquire_input, dxrt_cancel_input,
    dxrt_submit,   dxrt_release_output, dxrt_close_path, dxrt_unload,
};
static const dxs_module_info_t info = { DXS_MODULE_ABI, "dxrt", DXS_OPS_INFER, &ops, nullptr, nullptr };

extern "C" G_MODULE_EXPORT const dxs_module_info_t *dxs_module_entry(void) noexcept
{
    static const bool init = [] {
        GST_DEBUG_CATEGORY_INIT(dxs_dxrt_debug, "dxs-dxrt", 0, "DX-Stream DX-RT inference module");
        return true;
    }();
    (void)init;
    return &info;
}
