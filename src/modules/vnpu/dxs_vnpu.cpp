#include <gmodule.h>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include "dxs_hang.h"
#include "dxs_module.h"
#include "dxs_sync.h"
#include "vnpu_codec.h"
#include "vnpu_common.h"

#define GST_CAT_DEFAULT dxs_vnpu_debug

/* Two path kinds.
 * DXS_IN_ADDR: one path for every stream; an inference pipeline with host input on each device
 *   taken, VNPU_DEPTH tokens each.
 * DXS_IN_VNPU: one path per stream (the spec has a nonce); a processor pipeline on the spec's
 *   device. A relay thread puts its outputs, still on the device, into the device's inference
 *   pipeline, which the streams of the model share. That pipeline writes its outputs into a
 *   ring of OUT_POOL buffers and stalls until the oldest is released, and inputs queued behind
 *   such a stall come out reordered or lost: so a relay waits until fewer than OUT_POOL jobs
 *   were put since the oldest output still held (a closed path's outputs, released out of
 *   order, give no room until the older ones are back). The caller releases outputs in the
 *   order requests finish, so the wait is for the caller, never for a later request.
 *   DEV_WINDOW bounds the VNPU tokens of a device out, from acquire_input to release_output:
 *   a single caller thread feeding several devices in bursts keeps each one busy while it
 *   waits on another. */

#define MAX_OUT 16
#define POLL_MS 100
/* acquire_input waits this long for the device, submit twice that; then DXS_ERR_AGAIN */
#define WAIT_MS 100
#define PPU_MAX_REC 32768
#define NO_PTS UINT64_MAX
#define HOST_FLAGS (DXVNPU_PIPELINE_FLAG_DIRECT_INPUT | DXVNPU_PIPELINE_FLAG_DIRECT_OUTPUT)
/* output buffers of an inference pipeline, recycled oldest first (measured) */
#define OUT_POOL 8u
#define DEV_WINDOW 32u
static_assert(VNPU_DEPTH <= DEV_WINDOW && OUT_POOL <= DEV_WINDOW,
              "a pipeline ring holds DEV_WINDOW jobs");

namespace {

/* S_RETIRED: its device hung; the request ended, the slot is never used again */
enum { S_FREE, S_ACQUIRED, S_SUBMITTED, S_RELAYED, S_DONE, S_RETIRED };

struct slot_t;

/* a job put into a pipeline; s nullptr: its path is gone and the output is dropped */
struct job_t {
    slot_t *s;
    uint64_t pts;  /* expected output pts, NO_PTS: any */
    uint64_t ring; /* device inference: put index, so output buffer ring % OUT_POOL */
};

/* jobs in put order, the order the outputs come in */
struct ring_t {
    job_t e[DEV_WINDOW];
    uint32_t head, n;
    job_t &at(uint32_t i) noexcept { return e[(head + i) % DEV_WINDOW]; }
    void push(job_t j) noexcept { e[(head + n++) % DEV_WINDOW] = j; }
    job_t pop() noexcept
    {
        job_t j = e[head];
        head = (head + 1) % DEV_WINDOW;
        n--;
        return j;
    }
};

struct pipe_t {
    dxs_infer *h;
    pipe_t *to; /* processor: the inference pipeline it relays to */
    dxvnpu_pipeline_t pl;
    GThread *thr;
    dxs::Cond cond;      /* jobs or stop (h->lock) */
    dxs::Cond room;      /* device inference: busy fell, or a feeding path aborts (h->lock) */
    dxs::Mutex put_lock; /* ring push + put in one piece */
    ring_t q;
    /* ADDR: tokens out on this pipeline. Device inference: VNPU tokens of the device out, and
     * jobs of closed paths whose output is still to come */
    uint32_t out;
    /* device inference: relays let in, and put_n - done_n jobs put since the oldest output
     * not released (OUT_POOL at most); freed: released ones after it */
    uint32_t busy;
    uint64_t put_n, done_n;
    uint8_t freed[OUT_POOL];
    int32_t id;
    int stop, abort;
    int held; /* processor: its reader waits for room, its requests are not judged */
};

struct slot_t {
    vnpu_slot_t pub;
    dxs_path *p;
    pipe_t *pipe; /* ADDR: inference pipeline; VNPU: the path's processor */
    uint32_t state;
    int relayed;   /* put into the device's inference, ring not freed */
    uint64_t ring; /* its put index */
    uint64_t seq;
    gint64 t_put; /* submitted: put on the device, less the time waited for room */
    dxvnpu_buffer_t out;
    dxs_out_view_t views[MAX_OUT];
};

} // namespace

struct dxs_path {
    dxs_infer_t *h;
    dxs_path *next;  /* plock */
    dxs_path *wnext; /* lock: the paths the watch thread looks at */
    uint32_t kind, refs;
    vnpu_spec_t spec; /* DXS_IN_VNPU */
    uint32_t n_pipe, n_slot;
    std::unique_ptr<pipe_t[]> pipe;
    std::unique_ptr<slot_t[]> slot;
    pipe_t *infer;    /* DXS_IN_VNPU: the device's inference pipeline */
    uint32_t pending; /* submitted, callback not returned */
    uint32_t taken;   /* popped by a reader thread that still uses the slot */
};

struct dxs_infer {
    dxs_infer_event_cb cb;
    void *user;
    GstObject *log;
    char *model;
    char names[1 + MAX_OUT][DXVNPU_MAX_TENSOR_NAME];
    dxs_tensor_desc_t in_desc, out_desc[MAX_OUT];
    dxs_model_info_t info;
    uint32_t n_dev; /* devices taken: load's device or every one */
    int32_t dev[VNPU_MAX_DEV];
    dxs::Mutex plock; /* path list, inference pipelines; pipelines are built under it */
    dxs_path *paths;
    pipe_t *infer[VNPU_MAX_DEV]; /* by device id: fed by processors, built on first use */
    dxs::Mutex lock;  /* slots, rings and counters of every path and pipeline */
    dxs::Cond cond;   /* tokens back, jobs finished, stop */
    dxs_path *wpaths;
    dxs_hang_t hang[VNPU_MAX_DEV]; /* by device id */
    GThread *watch;
    bool stop;
};

static const uint8_t empty_out[1] = { 0 };

static dxs_dtype_t map_dtype(dxvnpu_data_type_t t) noexcept
{
    switch (t) {
    case DXVNPU_DTYPE_FLOAT: return DXS_DTYPE_F32;
    case DXVNPU_DTYPE_UINT8: return DXS_DTYPE_U8;
    case DXVNPU_DTYPE_INT8: return DXS_DTYPE_I8;
    case DXVNPU_DTYPE_UINT16: return DXS_DTYPE_U16;
    case DXVNPU_DTYPE_INT16: return DXS_DTYPE_I16;
    case DXVNPU_DTYPE_INT32: return DXS_DTYPE_I32;
    case DXVNPU_DTYPE_INT64: return DXS_DTYPE_I64;
    case DXVNPU_DTYPE_UINT32: return DXS_DTYPE_U32;
    case DXVNPU_DTYPE_UINT64: return DXS_DTYPE_U64;
    case DXVNPU_DTYPE_BBOX: return DXS_DTYPE_BBOX;
    case DXVNPU_DTYPE_FACE: return DXS_DTYPE_FACE;
    case DXVNPU_DTYPE_POSE: return DXS_DTYPE_POSE;
    default: return DXS_DTYPE_NONE;
    }
}

/* PPU outputs: variable count of fixed-size records; 0 otherwise */
static uint32_t ppu_rec(uint32_t dtype) noexcept
{
    switch (dtype) {
    case DXS_DTYPE_BBOX: return 32;
    case DXS_DTYPE_FACE: return 64;
    case DXS_DTYPE_POSE: return 256;
    default: return 0;
    }
}

/* vnpu tensors are packed: strides follow from shape */
static int make_desc(dxs_tensor_desc_t *d, char *name, const dxvnpu_tensor_info_t *t,
                     char *msg) noexcept
{
    std::memset(d, 0, sizeof *d);
    std::snprintf(name, DXVNPU_MAX_TENSOR_NAME, "%s", t->name);
    d->name = name;
    d->dtype = map_dtype(t->data_type);
    if (d->dtype == DXS_DTYPE_NONE) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: tensor %s has unsupported dtype %d", name,
                      static_cast<int>(t->data_type));
        return DXS_ERR_FORMAT;
    }
    if (uint32_t rec = ppu_rec(d->dtype)) {
        if (t->element_size != 0 && t->element_size != rec) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: tensor %s has element size %u, expected %u",
                          name, t->element_size, rec);
            return DXS_ERR_FORMAT;
        }
        /* model reports shape [1,-1]: expose PPU_MAX_REC records (yolov5 has 25200 anchors) */
        d->rank = 2;
        d->dims[0] = 1;
        d->dims[1] = PPU_MAX_REC;
        d->strides[0] = PPU_MAX_REC * rec;
        d->strides[1] = rec;
        d->elem_size = rec;
        d->storage = static_cast<size_t>(PPU_MAX_REC) * rec;
        return DXS_OK;
    }
    if (t->ndims == 0 || t->ndims > DXS_TENSOR_MAX_RANK || t->element_size == 0) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: tensor %s has rank %u, element size %u", name,
                      t->ndims, t->element_size);
        return DXS_ERR_FORMAT;
    }
    d->rank = t->ndims;
    d->elem_size = t->element_size;
    uint64_t stride = t->element_size;
    for (uint32_t k = d->rank; k-- > 0;) {
        if (t->shape[k] <= 0 || t->shape[k] > UINT32_MAX || stride > UINT32_MAX) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: tensor %s has bad shape", name);
            return DXS_ERR_FORMAT;
        }
        d->dims[k] = static_cast<uint32_t>(t->shape[k]);
        d->strides[k] = static_cast<uint32_t>(stride);
        stride *= d->dims[k];
    }
    if (stride != t->data_size) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: tensor %s size %llu does not match shape (%llu)",
                      name, static_cast<unsigned long long>(t->data_size),
                      static_cast<unsigned long long>(stride));
        return DXS_ERR_FORMAT;
    }
    d->storage = static_cast<size_t>(stride);
    return DXS_OK;
}

/* the processor writes NHWC u8 3-channel images of even size within its limits */
static bool proc_input_ok(const dxs_tensor_desc_t *d) noexcept
{
    const uint32_t mw = d->dims[2], mh = d->dims[1];
    return d->rank == 4 && d->dims[0] == 1 && d->dims[3] == 3 && d->dtype == DXS_DTYPE_U8 &&
           mw % 2 == 0 && mh % 2 == 0 && mw >= RGA_MIN_W && mw <= RGA_MAX_OUT && mh >= 2 &&
           mh <= RGA_MAX_OUT;
}

/* ---- output side ---- */

static int make_views(const dxs_infer_t *h, dxvnpu_buffer_t o, dxs_out_view_t *views,
                      char *msg) noexcept
{
    const void *base = nullptr;
    size_t size = 0;
    uint32_t cnt = 0;
    dxvnpu_status_t s;
    if ((s = dxvnpu_buffer_view(o, &base, &size)))
        return vnpu_fail(msg, "buffer_view", s);
    if ((s = dxvnpu_buffer_get_tensor_count(o, &cnt)))
        return vnpu_fail(msg, "buffer_get_tensor_count", s);
    if (cnt != h->info.num_outputs) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: output has %u tensors, model has %u", cnt,
                      h->info.num_outputs);
        return DXS_ERR_FORMAT;
    }
    for (uint32_t k = 0; k < cnt; k++) {
        dxvnpu_tensor_info_t ti;
        if ((s = dxvnpu_buffer_get_tensor_info(o, k, &ti)))
            return vnpu_fail(msg, "buffer_get_tensor_info", s);
        const dxs_tensor_desc_t *d = &h->out_desc[k];
        uint32_t rec = ppu_rec(d->dtype);
        bool ok = rec ? ti.data_size <= d->storage && ti.data_size % rec == 0 &&
                            (ti.element_size == 0 || ti.element_size == rec)
                      : ti.data_size == d->storage;
        if (!ok || (ti.data_size && !base) || ti.data_offset > size ||
            size - ti.data_offset < ti.data_size) {
            std::snprintf(msg, DXS_MSG_LEN,
                          "vnpu: output tensor %u has %llu bytes at %llu (element size %u), "
                          "model %zu", k, static_cast<unsigned long long>(ti.data_size),
                          static_cast<unsigned long long>(ti.data_offset), ti.element_size,
                          d->storage);
            return DXS_ERR_FORMAT;
        }
        views[k].data = ti.data_size ? static_cast<const uint8_t *>(base) + ti.data_offset
                                     : empty_out;
        views[k].bytes = static_cast<size_t>(ti.data_size);
    }
    return DXS_OK;
}


/* ---- readers ---- */

/* lock held: index of the job an output with that pts ends, the ones before it were lost.
 * No job expects it: the oldest, which reports the mismatch. */
static uint32_t match(pipe_t *d, bool have, uint64_t pts) noexcept
{
    if (!have)
        return 0;
    for (uint32_t i = 0; i < d->q.n; i++) {
        const uint64_t want = d->q.at(i).pts;
        if (want == NO_PTS || want == pts)
            return i;
    }
    return 0;
}

/* the request ends; sl was taken under the lock */
static void finish(dxs_infer_t *h, slot_t *sl, dxvnpu_buffer_t o, int st,
                   const char *msg) noexcept
{
    dxs_path *p = sl->p;
    const uint64_t seq = sl->seq;
    {
        std::unique_lock<dxs::Mutex> lock(h->lock);
        if (sl->state == S_RETIRED) {
            /* ended by the watch thread */
            p->taken--;
            h->cond.notify_all();
            lock.unlock();
            if (o)
                dxvnpu_buffer_release(&o);
            return;
        }
        sl->out = o;
        sl->state = S_DONE;
        if (st == DXS_OK)
            dxs_hang_done(&h->hang[sl->pipe->id], sl->t_put, g_get_monotonic_time());
    }
    if (st == DXS_OK)
        h->cb(h->user, DXS_INFER_DONE, seq, sl->views, DXS_OK, nullptr);
    else
        h->cb(h->user, DXS_INFER_ERROR, seq, nullptr, st, msg);
    std::lock_guard<dxs::Mutex> lock(h->lock);
    p->pending--;
    p->taken--;
    h->cond.notify_all();
}

/* finish with the log line: the path is still open while its requests finish */
static void finish_logged(dxs_infer_t *h, slot_t *sl, dxvnpu_buffer_t o, int st,
                          const char *msg) noexcept
{
    if (st == DXS_OK)
        GST_TRACE_OBJECT(h->log, "done seq=%" G_GUINT64_FORMAT " device=%d", sl->seq,
                         sl->pipe->id);
    else
        GST_DEBUG_OBJECT(h->log, "failed seq=%" G_GUINT64_FORMAT ": %s", sl->seq, msg);
    finish(h, sl, o, st, msg);
}

/* h->lock held: the output buffer of job ring is back; room opens as the oldest ones are */
static void ring_free(pipe_t *dev, uint64_t ring) noexcept
{
    dev->freed[ring % OUT_POOL] = 1;
    while (dev->done_n < dev->put_n && dev->freed[dev->done_n % OUT_POOL]) {
        dev->freed[dev->done_n++ % OUT_POOL] = 0;
        dev->busy--;
        dev->room.notify_one();
    }
}

/* processor output o of sl, still on the device, into the inference pipeline of from */
static void relay(dxs_infer_t *h, pipe_t *from, slot_t *sl, dxvnpu_buffer_t o,
                  uint64_t pts) noexcept
{
    pipe_t *to = from->to;
    GST_TRACE_OBJECT(h->log, "relay seq=%" G_GUINT64_FORMAT " device=%d", sl->seq, to->id);
    {
        std::unique_lock<dxs::Mutex> lock(h->lock);
        /* the caller holds the outputs: its requests waiting here are not the device's */
        const gint64 t0 = g_get_monotonic_time();
        from->held = 1;
        to->room.wait(lock, [to, from, sl] {
            return to->busy < OUT_POOL || from->abort || sl->state == S_RETIRED;
        });
        from->held = 0;
        const gint64 waited = g_get_monotonic_time() - t0;
        for (uint32_t i = 0; i < sl->p->n_slot; i++)
            if (sl->p->slot[i].pipe == from)
                sl->p->slot[i].t_put += waited;
        if (to->busy >= OUT_POOL || sl->state == S_RETIRED) {
            /* aborted or its device hung: the job is dropped */
            sl->p->taken--;
            h->cond.notify_all();
            lock.unlock();
            dxvnpu_buffer_release(&o);
            return;
        }
        to->busy++;
    }
    dxvnpu_status_t s;
    bool failed = false;
    {
        std::lock_guard<dxs::Mutex> put(to->put_lock);
        std::unique_lock<dxs::Mutex> lock(h->lock);
        if (sl->state == S_RETIRED) {
            to->busy--;
            to->room.notify_one();
            sl->p->taken--;
            h->cond.notify_all();
            lock.unlock();
            dxvnpu_buffer_release(&o);
            return;
        }
        sl->state = S_RELAYED;
        sl->relayed = 1;
        sl->ring = to->put_n++;
        to->q.push(job_t{ sl, pts, sl->ring });
        to->cond.notify_all();
        /* bounded by the watch thread: a hung device retires sl */
        do {
            lock.unlock();
            s = dxvnpu_pipeline_put_buffer(to->pl, o, WAIT_MS);
            lock.lock();
        } while (s == DXVNPU_TIMEOUT && sl->state == S_RELAYED && !from->abort);
        /* a failing device may have made the reader take and report the job already */
        if (s && to->q.n && to->q.at(to->q.n - 1).s == sl && sl->state == S_RELAYED) {
            /* never in the pipeline: no output buffer to wait for */
            to->q.n--;
            to->put_n--;
            to->busy--;
            to->room.notify_one();
            sl->relayed = 0;
            failed = true;
        } else {
            sl->p->taken--;
            h->cond.notify_all();
        }
    }
    /* put does not consume the handle */
    dxvnpu_buffer_release(&o);
    if (failed) {
        char msg[DXS_MSG_LEN];
        finish_logged(h, sl, nullptr, vnpu_fail(msg, "pipeline_put_buffer (inference)", s), msg);
    }
}

static void reader(pipe_t *d) noexcept
{
    dxs_infer_t *h = d->h;
    for (;;) {
        std::unique_lock<dxs::Mutex> lock(h->lock);
        d->cond.wait(lock, [d] { return d->q.n || d->stop; });
        if (d->abort || (!d->q.n && d->stop))
            return;
        lock.unlock();

        dxvnpu_buffer_t o = nullptr;
        dxvnpu_status_t s = dxvnpu_pipeline_get_buffer(d->pl, &o, POLL_MS);
        if (s == DXVNPU_TIMEOUT)
            continue;
        uint64_t pts = 0;
        const bool have = !s && o && dxvnpu_buffer_get_pts(o, &pts) == DXVNPU_OK;

        slot_t *lost[DEV_WINDOW];
        uint32_t n_lost = 0;
        lock.lock();
        if (!d->q.n) {
            /* submit rolled its job back while we waited */
            lock.unlock();
            if (o)
                dxvnpu_buffer_release(&o);
            continue;
        }
        const uint32_t k = s ? 0 : match(d, have, pts);
        job_t hit{};
        for (uint32_t i = 0; i <= k; i++) {
            const job_t j = d->q.pop();
            if (j.s) {
                j.s->p->taken++;
            } else {
                /* a closed path's job */
                d->out--;
                ring_free(d, j.ring);
            }
            if (i < k && j.s)
                lost[n_lost++] = j.s;
            hit = j;
        }
        if (k)
            h->cond.notify_all();
        lock.unlock();

        char msg[DXS_MSG_LEN];
        for (uint32_t i = 0; i < n_lost; i++) {
            std::snprintf(msg, sizeof msg, "vnpu: output of seq %llu lost",
                          static_cast<unsigned long long>(lost[i]->seq));
            finish_logged(h, lost[i], nullptr, DXS_ERR_FAILED, msg);
        }
        slot_t *sl = hit.s;
        if (!sl) {
            if (o)
                dxvnpu_buffer_release(&o);
            std::lock_guard<dxs::Mutex> l(h->lock);
            h->cond.notify_all();
            continue;
        }
        int st = DXS_OK;
        if (s != DXVNPU_OK) {
            st = vnpu_fail(msg, "pipeline_get_buffer", s);
        } else if (have && hit.pts != NO_PTS && pts != hit.pts) {
            st = DXS_ERR_FAILED;
            std::snprintf(msg, sizeof msg, "vnpu: output pts %llu, expected %llu (seq %llu)",
                          static_cast<unsigned long long>(pts),
                          static_cast<unsigned long long>(hit.pts),
                          static_cast<unsigned long long>(sl->seq));
        } else if (d->to) {
            relay(h, d, sl, o, have ? pts : NO_PTS);
            continue;
        } else {
            st = make_views(h, o, sl->views, msg);
        }
        if (st && o) {
            dxvnpu_buffer_release(&o);
            o = nullptr;
        }
        finish_logged(h, sl, o, st, msg);
    }
}

static gpointer reader_entry(gpointer d) noexcept
{
    reader(static_cast<pipe_t *>(d));
    return nullptr;
}

static bool start(pipe_t *d) noexcept
{
    d->thr = g_thread_try_new("dxs-vnpu", reader_entry, d, nullptr);
    return d->thr != nullptr;
}

/* abort: the reader quits now, else after its jobs */
static void stop(dxs_infer_t *h, pipe_t *d, bool abort) noexcept
{
    {
        std::lock_guard<dxs::Mutex> lock(h->lock);
        d->stop = 1;
        d->abort = abort;
        d->cond.notify_all();
        if (d->to)
            d->to->room.notify_all(); /* its reader may wait in relay */
    }
    if (d->thr)
        g_thread_join(d->thr);
    d->thr = nullptr;
}

/* every DXS_HANG_TICK_MS: a device hung ends its requests on it with DXS_ERR_TIMEOUT */
static gpointer watch(gpointer data) noexcept
{
    dxs_infer_t *h = static_cast<dxs_infer_t *>(data);
    std::unique_lock<dxs::Mutex> lock(h->lock);
    while (!h->cond.wait_until(lock, dxs::deadline_ms(DXS_HANG_TICK_MS), [h] { return h->stop; })) {
        const gint64 now = g_get_monotonic_time();
        gint64 oldest[VNPU_MAX_DEV] = {};
        for (dxs_path *p = h->wpaths; p; p = p->wnext)
            for (uint32_t i = 0; i < p->n_slot; i++) {
                const slot_t &sl = p->slot[i];
                gint64 &o = oldest[sl.pipe->id];
                if ((sl.state == S_SUBMITTED && !sl.pipe->held) || sl.state == S_RELAYED)
                    o = o ? std::min(o, sl.t_put) : sl.t_put;
            }
        for (uint32_t d = 0; d < h->n_dev; d++) {
            const int32_t id = h->dev[d];
            char msg[DXS_MSG_LEN];
            if (!dxs_hang_check(&h->hang[id], oldest[id], now, "vnpu", id, msg))
                continue;
            GST_WARNING_OBJECT(h->log, "hang: %s, its requests fail and their buffers are not reused", msg);
            for (dxs_path *p = h->wpaths; p; p = p->wnext) {
                for (uint32_t i = 0; i < p->n_slot; i++) {
                    slot_t &sl = p->slot[i];
                    if (sl.pipe->id != id || (sl.state != S_SUBMITTED && sl.state != S_RELAYED))
                        continue;
                    sl.state = S_RETIRED;
                    p->pending--;
                    h->cb(h->user, DXS_INFER_ERROR, sl.seq, nullptr, DXS_ERR_TIMEOUT, msg);
                }
                if (p->infer)
                    p->infer->room.notify_all(); /* relays waiting for room */
            }
            h->cond.notify_all();
        }
    }
    return nullptr;
}

/* lock held: X of the path's devices still answering, 0 when none */
static gint64 path_x(const dxs_infer_t *h, const dxs_path *p) noexcept
{
    gint64 x = 0;
    for (uint32_t i = 0; i < p->n_pipe; i++)
        if (!h->hang[p->pipe[i].id].hung)
            x = std::max(x, dxs_hang_x(&h->hang[p->pipe[i].id]));
    return x;
}

/* ---- pipelines ---- */

/* dev_in: device input from processors, else host direct input */
static dxvnpu_status_t build_infer(const dxs_infer_t *h, int32_t id, bool dev_in,
                                   dxvnpu_pipeline_t *pl, const char **what) noexcept
{
    dxvnpu_config_t ic = nullptr;
    dxvnpu_status_t s;
    *what = "inference_config";
    (s = dxvnpu_inference_config_create(&ic)) ||
        (s = dxvnpu_inference_config_set_model_path(ic, h->model)) ||
        (s = dxvnpu_inference_config_set_drop_policy(ic, DXVNPU_DROP_BLOCKING)) ||
        (dev_in && (s = dxvnpu_config_set_device_buffer_mode(ic, 1, 0)));
    if (!s) {
        *what = "pipeline_create";
        s = dxvnpu_pipeline_create(pl, ic, dev_in ? DXVNPU_PIPELINE_FLAG_DIRECT_OUTPUT : HOST_FLAGS,
                                   id);
    }
    if (ic)
        dxvnpu_config_destroy(&ic);
    return s;
}

/* frames of the spec in, the model image out on the device */
static dxvnpu_status_t build_proc(const dxs_infer_t *h, const vnpu_spec_t *sp,
                                  dxvnpu_pipeline_t *pl, const char **what) noexcept
{
    dxvnpu_config_t pc = nullptr;
    const uint32_t mw = h->in_desc.dims[2], mh = h->in_desc.dims[1];
    const bool host = sp->mem == DXS_MEM_CPU;
    dxvnpu_status_t s;
    *what = "processor_config";
    (s = dxvnpu_processor_config_create(&pc)) ||
        (s = dxvnpu_processor_config_set_input_format(pc, sp->width, sp->height,
                                                      vnpu_format(sp->format))) ||
        (s = dxvnpu_processor_config_set_output_format(
             pc, mw, mh, sp->color == DXS_COLOR_BGR ? DXVNPU_COLOR_BGR888
                                                    : DXVNPU_COLOR_RGB888)) ||
        (s = dxvnpu_processor_config_set_keep_aspect_ratio(pc, sp->keep ? 1 : 0)) ||
        (s = dxvnpu_processor_config_set_letterbox_color(pc, sp->pad * 0x010101u)) ||
        (s = dxvnpu_config_set_device_buffer_mode(pc, host ? 0 : 1, 1));
    if (!s) {
        *what = "pipeline_create";
        s = dxvnpu_pipeline_create(
            pl, pc, host ? DXVNPU_PIPELINE_FLAG_DIRECT_INPUT : DXVNPU_PIPELINE_FLAG_NONE,
            sp->device);
    }
    if (pc)
        dxvnpu_config_destroy(&pc);
    return s;
}

/* creation fails transiently on a busy device: one retry */
template <class F>
static dxvnpu_status_t build(const dxs_infer_t *h, dxvnpu_pipeline_t *pl, F make) noexcept
{
    dxvnpu_status_t s = make(pl);
    if (s && s != DXVNPU_ERROR_INVALID_ARGUMENT) {
        GST_DEBUG_OBJECT(h->log, "pipeline creation failed (%d %s), retrying once",
                         static_cast<int>(s), dxvnpu_status_string(s));
        *pl = nullptr;
        g_usleep(200 * 1000);
        s = make(pl);
    }
    if (s)
        *pl = nullptr;
    return s;
}

/* plock held: the device's inference pipeline fed by processors, built once */
static int infer_pipe(dxs_infer_t *h, int32_t id, pipe_t **out, char *msg) noexcept
{
    if (!h->infer[id]) {
        auto *d = new pipe_t();
        const char *what = "";
        dxvnpu_status_t s = build(h, &d->pl, [h, id, &what](dxvnpu_pipeline_t *pl) {
            return build_infer(h, id, true, pl, &what);
        });
        if (s) {
            int st = vnpu_fail(msg, what, s);
            delete d;
            return st;
        }
        d->h = h;
        d->id = id;
        if (!start(d)) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: cannot start reader thread");
            dxvnpu_pipeline_destroy(&d->pl);
            delete d;
            return DXS_ERR_FAILED;
        }
        h->infer[id] = d;
        GST_DEBUG_OBJECT(h->log, "device %d inference pipeline for processors built", id);
    }
    *out = h->infer[id];
    return DXS_OK;
}

/* stops the path's readers (after its requests, X of its live devices at most; a hung device
 * ends them meanwhile) and frees it. The jobs it left in the inference pipeline become
 * nobody's: the reader drops their outputs. A hung device's buffers and pipeline leak. */
static void destroy_path(dxs_path *p) noexcept
{
    dxs_infer_t *h = p->h;
    bool abort;
    {
        std::unique_lock<dxs::Mutex> lock(h->lock);
        const gint64 x = path_x(h, p);
        if (x)
            h->cond.wait_until(lock, dxs::deadline_ms(x / 1000 + DXS_HANG_TICK_MS),
                               [p] { return !p->pending; });
        for (dxs_path **pp = &h->wpaths; *pp; pp = &(*pp)->wnext)
            if (*pp == p) {
                *pp = p->wnext;
                break;
            }
        abort = p->pending != 0;
        if (abort)
            GST_WARNING_OBJECT(h->log, "path kind=%u: %u requests still out after %lld ms, "
                               "dropped", p->kind, p->pending, static_cast<long long>(x / 1000));
        else
            GST_DEBUG_OBJECT(h->log, "destroy path kind=%u pipes=%u x=%lld ms", p->kind,
                             p->n_pipe, static_cast<long long>(x / 1000));
    }
    for (uint32_t i = 0; i < p->n_pipe; i++) {
        bool hung;
        {
            std::lock_guard<dxs::Mutex> lock(h->lock);
            hung = h->hang[p->pipe[i].id].hung;
        }
        stop(h, &p->pipe[i], abort || hung);
    }
    {
        std::unique_lock<dxs::Mutex> lock(h->lock);
        pipe_t *dev = p->infer;
        if (dev) {
            for (uint32_t i = 0; i < dev->q.n; i++)
                if (dev->q.at(i).s && dev->q.at(i).s->p == p)
                    dev->q.at(i).s = nullptr;
            /* the device reader may still report one */
            h->cond.wait(lock, [p] { return !p->taken; });
            for (uint32_t i = 0; i < p->n_slot; i++) {
                slot_t *sl = &p->slot[i];
                /* a relayed job is counted back when its output comes; a retired one never */
                if (sl->state == S_FREE || sl->state == S_RELAYED || sl->state == S_RETIRED)
                    continue;
                dev->out--;
                if (sl->relayed)
                    ring_free(dev, sl->ring);
            }
            h->cond.notify_all();
        }
    }
    std::unique_lock<dxs::Mutex> lock(h->lock);
    for (uint32_t i = 0; i < p->n_slot; i++) {
        slot_t *sl = &p->slot[i];
        if (h->hang[sl->pipe->id].hung)
            continue;
        lock.unlock();
        if (sl->out)
            dxvnpu_buffer_release(&sl->out);
        if (sl->pub.in)
            dxvnpu_buffer_release(&sl->pub.in);
        /* pub.frame: an unsubmitted device frame keeps its reference with its owner */
        lock.lock();
    }
    for (uint32_t i = 0; i < p->n_pipe; i++) {
        if (h->hang[p->pipe[i].id].hung) {
            GST_WARNING_OBJECT(h->log, "device %d did not respond: its pipeline and buffers "
                               "leak", p->pipe[i].id);
            continue;
        }
        lock.unlock();
        if (p->pipe[i].pl)
            dxvnpu_pipeline_destroy(&p->pipe[i].pl);
        lock.lock();
    }
    lock.unlock();
    delete p;
}

static int check_spec(const dxs_infer_t *h, const dxs_path_spec_t *spec, vnpu_spec_t *sp,
                      char *msg) noexcept
{
    if (!(h->info.in_kinds & DXS_IN_BIT(DXS_IN_VNPU))) {
        std::snprintf(msg, DXS_MSG_LEN,
                      "vnpu: the processor cannot write the model input (%ux%ux%u)",
                      h->in_desc.dims[1], h->in_desc.dims[2], h->in_desc.dims[3]);
        return DXS_ERR_FORMAT;
    }
    if (!spec || spec->size != sizeof *sp) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: path spec of %u bytes is not a vnpu spec",
                      spec ? spec->size : 0);
        return DXS_ERR_FORMAT;
    }
    std::memcpy(sp, spec->bytes, sizeof *sp);
    if (sp->magic != VNPU_SPEC_MAGIC || sp->mem > DXS_MEM_VNPU || sp->format > DXS_PIX_BGR ||
        sp->format == DXS_PIX_I420 || (sp->mem == DXS_MEM_VNPU && sp->format != DXS_PIX_NV12) ||
        sp->width < RGA_MIN_W || sp->width > RGA_MAX_IN || sp->height < 2 ||
        sp->height > RGA_MAX_IN) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: path spec not taken (%ux%u format %u mem %u)",
                      sp->width, sp->height, sp->format, sp->mem);
        return DXS_ERR_FORMAT;
    }
    for (uint32_t i = 0; i < h->n_dev; i++)
        if (h->dev[i] == sp->device)
            return DXS_OK;
    std::snprintf(msg, DXS_MSG_LEN, "vnpu: path on device %d, the model is loaded on %s",
                  sp->device, h->n_dev == 1 ? "another" : "others");
    return DXS_ERR_FORMAT;
}

/* ---- ops ---- */

static void vnpu_unload(dxs_infer_t *h) noexcept;

namespace {

struct InferUnload {
    void operator()(dxs_infer_t *h) const noexcept { vnpu_unload(h); }
};

} // namespace

static int vnpu_load(const char *path, int32_t device, dxs_infer_event_cb cb, void *user,
                     GstObject *log, dxs_infer_t **out, char msg[DXS_MSG_LEN]) noexcept
{
    dxvnpu_status_t s;
    int st;

    if (!out || !cb) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: load: bad argument");
        return DXS_ERR_INVALID;
    }
    *out = nullptr;
    GST_DEBUG_OBJECT(log, "load path=%s device=%d", path ? path : "", device);
    if (!path || access(path, R_OK)) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: cannot read model %s", path ? path : "(null)");
        return DXS_ERR_NOT_FOUND;
    }
    uint64_t n_dev = 0;
    if ((st = vnpu_devices(&n_dev, msg)))
        return st;
    if (device < -1 || (device >= 0 && (static_cast<uint64_t>(device) >= n_dev ||
                                        device >= static_cast<int32_t>(VNPU_MAX_DEV)))) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: device %d not present (%llu devices)", device,
                      static_cast<unsigned long long>(n_dev));
        return DXS_ERR_NOT_FOUND;
    }
    uint32_t n_in = 0, n_out = 0;
    if ((s = dxvnpu_get_model_input_tensor_count(path, &n_in)) ||
        (s = dxvnpu_get_model_output_tensor_count(path, &n_out)))
        return vnpu_fail(msg, "get_model_tensor_count", s);
    if (n_in != 1 || n_out == 0 || n_out > MAX_OUT) {
        std::snprintf(msg, DXS_MSG_LEN,
                      "vnpu: model has %u inputs, %u outputs (need 1 input, 1..%d outputs)", n_in,
                      n_out, MAX_OUT);
        return DXS_ERR_FORMAT;
    }

    /* () zero-initializes the C members, like calloc */
    std::unique_ptr<dxs_infer_t, InferUnload> h(new dxs_infer());
    h->cb = cb;
    h->user = user;
    h->log = log;
    h->model = g_strdup(path);
    for (uint64_t i = 0; i < n_dev && i < VNPU_MAX_DEV; i++)
        if (device < 0 || i == static_cast<uint64_t>(device))
            h->dev[h->n_dev++] = static_cast<int32_t>(i);

    dxvnpu_tensor_info_t ti;
    if ((s = dxvnpu_get_model_input_tensor_info(path, 0, &ti)))
        return vnpu_fail(msg, "get_model_input_tensor_info", s);
    if ((st = make_desc(&h->in_desc, h->names[0], &ti, msg)))
        return st;
    for (uint32_t k = 0; k < n_out; k++) {
        if ((s = dxvnpu_get_model_output_tensor_info(path, k, &ti)))
            return vnpu_fail(msg, "get_model_output_tensor_info", s);
        if ((st = make_desc(&h->out_desc[k], h->names[1 + k], &ti, msg)))
            return st;
    }
    h->info.num_inputs = 1;
    h->info.inputs = &h->in_desc;
    h->info.num_outputs = n_out;
    h->info.outputs = h->out_desc;
    h->info.in_kinds = DXS_IN_BIT(DXS_IN_ADDR) |
                       (proc_input_ok(&h->in_desc) ? DXS_IN_BIT(DXS_IN_VNPU) : 0u);
    for (dxs_hang_t &d : h->hang)
        dxs_hang_init(&d);
    if (!(h->watch = g_thread_try_new("dxs-vnpu-watch", watch, h.get(), nullptr))) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: cannot start the device watch thread");
        return DXS_ERR_FAILED;
    }
    GST_DEBUG_OBJECT(log, "loaded outputs=%u devices=%u processor input=%d", n_out, h->n_dev,
                     !!(h->info.in_kinds & DXS_IN_BIT(DXS_IN_VNPU)));
    *out = h.release();
    return DXS_OK;
}

static const dxs_model_info_t *vnpu_info(dxs_infer_t *h) noexcept { return &h->info; }

static int vnpu_open_path(dxs_infer_t *h, uint32_t kind, const dxs_path_spec_t *spec,
                          dxs_path_t **out, uint32_t *depth, char msg[DXS_MSG_LEN]) noexcept
{
    if (!h || !out || !depth) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: open_path: bad argument");
        return DXS_ERR_INVALID;
    }
    *out = nullptr;
    vnpu_spec_t sp{};
    if (kind == DXS_IN_VNPU) {
        if (int st = check_spec(h, spec, &sp, msg))
            return st;
    } else if (kind != DXS_IN_ADDR || (spec && spec->size)) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: input kind %u (spec %u bytes) not taken", kind,
                      spec ? spec->size : 0);
        return DXS_ERR_FORMAT;
    }

    std::lock_guard<dxs::Mutex> pl(h->plock);
    for (dxs_path *p = h->paths; p; p = p->next) {
        if (p->kind == kind && !std::memcmp(&p->spec, &sp, sizeof sp)) {
            p->refs++;
            GST_DEBUG_OBJECT(h->log, "open path kind=%u refs=%u", kind, p->refs);
            *depth = p->n_slot;
            *out = p;
            return DXS_OK;
        }
    }

    pipe_t *dev = nullptr;
    if (kind == DXS_IN_VNPU)
        if (int st = infer_pipe(h, sp.device, &dev, msg))
            return st;
    auto *p = new dxs_path();
    p->h = h;
    p->kind = kind;
    p->spec = sp;
    p->infer = dev;
    const uint32_t n = kind == DXS_IN_ADDR ? h->n_dev : 1;
    p->pipe.reset(new pipe_t[n]());
    dxvnpu_status_t s = DXVNPU_OK;
    const char *what = "";
    for (uint32_t i = 0; i < n; i++) {
        const int32_t id = kind == DXS_IN_ADDR ? h->dev[i] : sp.device;
        pipe_t *d = &p->pipe[p->n_pipe];
        s = build(h, &d->pl, [h, kind, id, &sp, &what](dxvnpu_pipeline_t *pl) {
            return kind == DXS_IN_ADDR ? build_infer(h, id, false, pl, &what)
                                       : build_proc(h, &sp, pl, &what);
        });
        if (s) {
            vnpu_fail(msg, what, s);
            GST_DEBUG_OBJECT(h->log, "device %d left out: %s", id, msg);
            continue;
        }
        d->h = h;
        d->id = id;
        d->to = dev;
        p->n_pipe++;
    }
    if (!p->n_pipe) {
        int st = vnpu_map_code(s);
        if (s == DXVNPU_ERROR_INVALID_ARGUMENT) {
            size_t len = std::strlen(msg);
            std::snprintf(msg + len, DXS_MSG_LEN - len, " (processor %ux%u format %u)",
                          sp.width, sp.height, sp.format);
            st = DXS_ERR_FORMAT;
        }
        delete p;
        return st;
    }
    p->n_slot = p->n_pipe * VNPU_DEPTH;
    p->slot.reset(new slot_t[p->n_slot]());
    for (uint32_t i = 0; i < p->n_slot; i++) {
        p->slot[i].p = p;
        p->slot[i].pipe = &p->pipe[i / VNPU_DEPTH];
        p->slot[i].pub.spec = &p->spec;
    }
    for (uint32_t i = 0; i < p->n_pipe; i++) {
        if (!start(&p->pipe[i])) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: cannot start reader thread");
            destroy_path(p);
            return DXS_ERR_FAILED;
        }
    }
    p->refs = 1;
    p->next = h->paths;
    h->paths = p;
    {
        std::lock_guard<dxs::Mutex> lock(h->lock);
        p->wnext = h->wpaths;
        h->wpaths = p;
    }
    *depth = p->n_slot;
    if (kind == DXS_IN_VNPU)
        GST_DEBUG_OBJECT(h->log, "open path kind=%u device=%d %ux%u format=%u mem=%u depth=%u",
                         kind, sp.device, sp.width, sp.height, sp.format, sp.mem, p->n_slot);
    else
        GST_DEBUG_OBJECT(h->log, "open path kind=%u pipes=%u depth=%u", kind, p->n_pipe,
                         p->n_slot);
    *out = p;
    return DXS_OK;
}

/* host direct input needed: infer-only paths and processor paths fed from host memory */
static bool host_input(const dxs_path *p) noexcept
{
    return p->kind == DXS_IN_ADDR || p->spec.mem == DXS_MEM_CPU;
}

/* lock held: the token is back */
static void put_back(dxs_infer_t *h, slot_t *sl) noexcept
{
    sl->state = S_FREE;
    sl->pipe->out--;
    if (pipe_t *dev = sl->p->infer) {
        dev->out--;
        if (sl->relayed)
            ring_free(dev, sl->ring);
    }
    sl->relayed = 0;
    h->cond.notify_all();
}

static int vnpu_acquire_input(dxs_path_t *p, dxs_in_buf_t *buf, char msg[DXS_MSG_LEN]) noexcept
{
    if (!p || !buf) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: acquire_input: bad argument");
        return DXS_ERR_INVALID;
    }
    dxs_infer_t *h = p->h;
    pipe_t *dev = p->infer;
    std::unique_lock<dxs::Mutex> lock(h->lock);
    if (dev && !h->cond.wait_until(lock, dxs::deadline_ms(WAIT_MS), [h, dev] {
            return dev->out < DEV_WINDOW || h->hang[dev->id].hung;
        })) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: acquire_input: %u requests out on device %d",
                      DEV_WINDOW, dev->id);
        return DXS_ERR_AGAIN;
    }
    /* least busy pipe; on it a free slot still holding a direct input */
    slot_t *sl = nullptr;
    bool live = false;
    for (uint32_t i = 0; i < p->n_slot; i++) {
        slot_t *c = &p->slot[i];
        if (h->hang[c->pipe->id].hung)
            continue;
        live = true;
        if (c->state != S_FREE)
            continue;
        if (sl) {
            const uint32_t a = c->pipe->out, b = sl->pipe->out;
            if (a > b || (a == b && (sl->pub.in || !c->pub.in)))
                continue;
        }
        sl = c;
    }
    if (!live) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: acquire_input: the device stopped responding");
        return DXS_ERR_DEVICE;
    }
    if (!sl) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: acquire_input: all %u inputs of the path are out",
                      p->n_slot);
        return DXS_ERR_FAILED;
    }
    sl->state = S_ACQUIRED;
    sl->pipe->out++;
    if (dev)
        dev->out++;
    lock.unlock();

    if (host_input(p) && !sl->pub.in) {
        dxvnpu_buffer_t b = nullptr;
        void *ptr = nullptr;
        size_t cap = 0;
        dxvnpu_status_t s = dxvnpu_pipeline_acquire_input_buffer(sl->pipe->pl, &b, WAIT_MS);
        int st = s ? vnpu_fail(msg, "pipeline_acquire_input_buffer", s) : DXS_OK;
        if (s == DXVNPU_TIMEOUT)
            st = DXS_ERR_AGAIN;
        if (!st && (s = dxvnpu_buffer_map(b, &ptr, &cap)))
            st = vnpu_fail(msg, "buffer_map", s);
        if (!st && p->kind == DXS_IN_ADDR && cap < h->in_desc.storage) {
            std::snprintf(msg, DXS_MSG_LEN,
                          "vnpu: direct input holds %zu bytes, model needs %zu", cap,
                          h->in_desc.storage);
            st = DXS_ERR_FAILED;
        }
        if (st) {
            if (b)
                dxvnpu_buffer_release(&b);
            lock.lock();
            put_back(h, sl);
            return st;
        }
        sl->pub.in = b;
        sl->pub.ptr = ptr;
        sl->pub.cap = cap;
    }
    sl->pub.size = 0;
    sl->pub.frame = nullptr;
    *buf = dxs_in_buf_t{};
    buf->token = static_cast<uint64_t>(sl - p->slot.get());
    buf->kind = p->kind;
    buf->fd = -1;
    if (p->kind == DXS_IN_ADDR) {
        buf->data = sl->pub.ptr;
        buf->size = h->in_desc.storage;
    } else {
        buf->slot = &sl->pub;
    }
    GST_TRACE_OBJECT(h->log, "acquire token=%" G_GUINT64_FORMAT " device=%d", buf->token,
                     sl->pipe->id);
    return DXS_OK;
}

static void vnpu_cancel_input(dxs_path_t *p, uint64_t token) noexcept
{
    if (!p || token >= p->n_slot)
        return;
    std::lock_guard<dxs::Mutex> lock(p->h->lock);
    slot_t *sl = &p->slot[token];
    if (sl->state != S_ACQUIRED)
        return;
    GST_TRACE_OBJECT(p->h->log, "cancel token=%" G_GUINT64_FORMAT, token);
    /* a direct input must be put before release: kept for the next acquire */
    sl->pub.size = 0;
    sl->pub.frame = nullptr;
    put_back(p->h, sl);
}

static int vnpu_submit(dxs_path_t *p, uint64_t token, uint64_t seq,
                       char msg[DXS_MSG_LEN]) noexcept
{
    if (!p || token >= p->n_slot) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: submit: bad token");
        return DXS_ERR_INVALID;
    }
    dxs_infer_t *h = p->h;
    slot_t *sl = &p->slot[token];
    {
        std::lock_guard<dxs::Mutex> lock(h->lock);
        if (sl->state != S_ACQUIRED) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: submit: token %llu not acquired",
                          static_cast<unsigned long long>(token));
            return DXS_ERR_INVALID;
        }
        if (h->hang[sl->pipe->id].hung) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: device %d stopped responding", sl->pipe->id);
            return DXS_ERR_DEVICE;
        }
    }
    pipe_t *d = sl->pipe;
    const bool host = host_input(p);
    const vnpu_slot_t pub = sl->pub;
    const size_t size = p->kind == DXS_IN_ADDR ? h->in_desc.storage : pub.size;
    if (host ? !pub.in || !size : !pub.frame) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: submit: token %llu has no input written",
                      static_cast<unsigned long long>(token));
        return DXS_ERR_INVALID;
    }
    uint64_t pts = seq;
    dxvnpu_status_t s;
    if (host) {
        if ((s = dxvnpu_buffer_set_size(pub.in, size)))
            return vnpu_fail(msg, "buffer_set_size", s);
        if ((s = dxvnpu_buffer_set_pts(pub.in, seq)))
            return vnpu_fail(msg, "buffer_set_pts", s);
    } else if (dxvnpu_buffer_get_pts(pub.frame, &pts)) {
        /* processor outputs keep the device frame's pts, not seq */
        pts = NO_PTS;
    }

    std::lock_guard<dxs::Mutex> put(d->put_lock);
    {
        /* the output can arrive (and the token come back) before put returns */
        std::lock_guard<dxs::Mutex> lock(h->lock);
        sl->state = S_SUBMITTED;
        sl->seq = seq;
        sl->t_put = g_get_monotonic_time();
        sl->pub.in = nullptr;
        sl->pub.ptr = nullptr;
        sl->pub.cap = 0;
        sl->pub.size = 0;
        sl->pub.frame = nullptr;
        d->q.push(job_t{ sl, pts, 0 });
        p->pending++;
        d->cond.notify_all();
    }
    /* a full pipeline: one wait for room, once more, then DXS_ERR_AGAIN */
    s = dxvnpu_pipeline_put_buffer(d->pl, host ? pub.in : pub.frame, WAIT_MS);
    if (s == DXVNPU_TIMEOUT)
        s = dxvnpu_pipeline_put_buffer(d->pl, host ? pub.in : pub.frame, WAIT_MS);
    int st = DXS_OK;
    bool restored = false;
    if (s) {
        std::lock_guard<dxs::Mutex> lock(h->lock);
        /* a failing device may have made the reader take and report this job already */
        if (d->q.n && d->q.at(d->q.n - 1).s == sl && sl->state == S_SUBMITTED &&
            sl->seq == seq) {
            d->q.n--;
            p->pending--;
            sl->state = S_ACQUIRED;
            sl->pub = pub;
            restored = true;
            st = vnpu_fail(msg, "pipeline_put_buffer", s);
            if (s == DXVNPU_TIMEOUT)
                st = DXS_ERR_AGAIN;
            h->cond.notify_all();
        }
    }
    if (host && !restored) {
        dxvnpu_buffer_t in = pub.in;
        dxvnpu_buffer_release(&in);
    }
    if (!st)
        GST_TRACE_OBJECT(h->log, "submit seq=%" G_GUINT64_FORMAT " token=%" G_GUINT64_FORMAT
                         " device=%d", seq, token, d->id);
    return st;
}

static void vnpu_release_output(dxs_path_t *p, uint64_t token) noexcept
{
    if (!p || token >= p->n_slot)
        return;
    dxvnpu_buffer_t o = nullptr;
    {
        std::lock_guard<dxs::Mutex> lock(p->h->lock);
        slot_t *sl = &p->slot[token];
        if (sl->state != S_DONE)
            return;
        o = sl->out;
        sl->out = nullptr;
        put_back(p->h, sl);
        GST_TRACE_OBJECT(p->h->log, "release token=%" G_GUINT64_FORMAT, token);
    }
    if (o)
        dxvnpu_buffer_release(&o);
}

static void vnpu_close_path(dxs_path_t *p) noexcept
{
    if (!p)
        return;
    dxs_infer_t *h = p->h;
    {
        std::lock_guard<dxs::Mutex> pl(h->plock);
        if (--p->refs)
            return;
        for (dxs_path **pp = &h->paths; *pp; pp = &(*pp)->next) {
            if (*pp == p) {
                *pp = p->next;
                break;
            }
        }
    }
    destroy_path(p);
}

static void vnpu_unload(dxs_infer_t *h) noexcept
{
    if (!h)
        return;
    GST_DEBUG_OBJECT(h->log, "unload");
    {
        std::lock_guard<dxs::Mutex> pl(h->plock);
        while (dxs_path *p = h->paths) {
            h->paths = p->next;
            destroy_path(p);
        }
    }
    if (h->watch) {
        {
            std::lock_guard<dxs::Mutex> lock(h->lock);
            h->stop = true;
            h->cond.notify_all();
        }
        g_thread_join(h->watch);
    }
    for (pipe_t *&d : h->infer) {
        if (!d)
            continue;
        stop(h, d, true);
        if (h->hang[d->id].hung) {
            GST_WARNING_OBJECT(h->log, "unload: device %d did not respond, its inference "
                               "pipeline leaks", d->id);
            continue;
        }
        if (d->pl)
            dxvnpu_pipeline_destroy(&d->pl);
        delete d;
        d = nullptr;
    }
    g_free(h->model);
    delete h;
}

static const dxs_infer_ops_t ops = {
    vnpu_load,        vnpu_info,           vnpu_open_path,  vnpu_acquire_input,
    vnpu_cancel_input, vnpu_submit,        vnpu_release_output, vnpu_close_path,
    vnpu_unload,
};
static const dxs_module_info_t info = { DXS_MODULE_ABI, "vnpu", DXS_OPS_INFER, &ops, &vnpu_pre_ops,
                                        dxs_vnpu_codec_register };

extern "C" G_MODULE_EXPORT const dxs_module_info_t *dxs_module_entry(void) noexcept
{
    static const bool init = [] {
        GST_DEBUG_CATEGORY_INIT(dxs_vnpu_debug, "dxs-vnpu", 0, "DX-Stream vnpu module");
        return true;
    }();
    (void)init;
    return &info;
}
