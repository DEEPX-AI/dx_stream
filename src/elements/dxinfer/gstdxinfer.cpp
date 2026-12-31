#include "gstdxinfer.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <gst/allocators/gstdmabuf.h>
#include <gst/video/video.h>
#include <dxstream/dxs_c_api.h>
#include "dxs_infer_ops.h"
#include "dxs_module.h"
#include "dxs_params.h"
#include "dxs_post.h"
#include "dxs_pre_builtin.h"
#include "dxs_stats.h"
#include "dxs_sync.h"
#include "dxs_vnpu_memory.h"
#include "dxs_wrap.h"
#include "pp_loader.h"
#include "mem_adapter.h"
#include "meta_writer.h"
#include "pp_adapter.h"
#include "stream_query.h"

GST_DEBUG_CATEGORY_STATIC(dxinfer_debug);
#define GST_CAT_DEFAULT dxinfer_debug
#ifdef G_OS_WIN32
#define DXRT_INSTALL_HINT "the DX-RT v2 MSI (it puts DEEPX\\Runtime\\bin on PATH)"
#else
#define DXRT_INSTALL_HINT "the dxrt-v2 package"
#endif

/* Stages: A load (NULL->READY), B caps queries, C per-stream preprocessor + path (first
 * inferred frame, layout or caps change), D per frame / object (chain submits, src task
 * takes results as they finish and pushes in order), E teardown (caps change, flush, stop). */

typedef enum { MODE_PRIMARY, MODE_SECONDARY } DxInferMode;
typedef enum { COLOR_RGB, COLOR_BGR } DxInferColor;

enum {
    PROP_0, PROP_MODEL_PATH, PROP_MODE, PROP_BACKEND, PROP_INFERENCE_ID, PROP_KEEP_RATIO,
    PROP_PAD_VALUE, PROP_COLOR_FORMAT, PROP_ROI, PROP_TARGET_CLASS_ID, PROP_TARGET_INFERENCE_ID,
    PROP_MIN_W, PROP_MIN_H, PROP_INTERVAL, PROP_ATTACH_TENSORS, PROP_LIBRARY,
    PROP_PP_PARAMS, PROP_PP_ERRORS, PROP_PRE_LIBRARY, PROP_PRE_CONFIG, PROP_PRE_ERRORS,
    PROP_PREPROCESSOR, PROP_DEVICE_ID, PROP_INPUT_MEAN, PROP_INPUT_STD, PROP_MAX_FAILURES,
    PROP_STATS,
};

/* Preprocessor priority, first usable wins; absent modules are skipped. preprocessor=<name>
 * keeps only that one (unusable: ERROR). A preprocessor library forces "custom". vnpu leads
 * only for the vnpu backend: with dxrt its output is copied to host (102: 26 fps vs 82). */
static const char *const PRE_PRIMARY[] = { "rga", "gles", "libyuv", "vnpu", nullptr };
static const char *const PRE_PRIMARY_VNPU[] = { "vnpu", "rga", "gles", "libyuv", nullptr };
static const char *const PRE_SECONDARY[] = { "rga", "gles", "libyuv", nullptr };
static const char *const PRE_CUSTOM[] = { "custom", nullptr };

static const uint32_t KIND_ORDER[] = DXS_IN_KIND_ORDER;
/* caps the track forget window so a huge interval does not keep every track forever */
static const guint64 kTrackForgetMaxFrames = 300;

namespace {

struct BufferUnref {
    void operator()(GstBuffer *b) const noexcept { gst_buffer_unref(b); }
};

struct EventUnref {
    void operator()(GstEvent *e) const noexcept { gst_event_unref(e); }
};

struct req_t;
struct stream_t;

struct item_t {
    std::unique_ptr<GstBuffer, BufferUnref> buf; /* either buf or ev */
    std::unique_ptr<GstEvent, EventUnref> ev;
    guint pending = 0;         /* 1 while the chain still submits */
    bool dropped = false;      /* flushed while the chain held it (in limbo) */
    std::deque<req_t *> reqs;  /* unfinished, seq order, owned by Impl::by_seq */
    gint64 t_in = 0;           /* chain entry, for the latency estimate */
};

typedef enum { REQ_PENDING, REQ_DONE, REQ_FAILED } req_state_t;

struct req_t {
    uint64_t seq = 0, token = 0;
    dxs_path_t *path = nullptr;
    item_t *it = nullptr; /* nullptr once the item is dropped */
    stream_t *st = nullptr;
    guint sid = 0;
    dxs_object_t *obj = nullptr; /* secondary target */
    dxs_placement_t pl{};
    req_state_t state = REQ_PENDING;
    gint64 t_submit = 0;
    std::vector<dxs_out_view_t> outs; /* valid until release_output */
    std::string why;                  /* REQ_FAILED: the backend's reason */
    bool first = false;               /* REQ_FAILED: first failure after a success */
};

struct cand_t {
    const dxs_preprocess_ops_t *ops;
    std::string name;
    uint32_t kinds; /* dst_kinds the model takes */
};

struct path_rec_t {
    uint32_t depth = 1, out = 0, refs = 0;
};

/* streaming thread only, except inflight (lock) */
struct stream_t {
    mem_caps_t mc;
    bool has_caps = false, dirty = false;
    bool read_warned = false; /* a frame that could not be read was reported */
    bool map_cpu = false;     /* dmabuf frames are mapped: no preprocessor took them as fds */
    bool vnpu_off = false;    /* device frames refused: they pass until upstream renegotiates */
    const cand_t *cand = nullptr;
    dxs_pre_t *pre = nullptr;
    dxs_path_t *path = nullptr;
    uint32_t kind = 0;
    dxs_pre_t *cpu = nullptr; /* auto: libyuv for targets rga refuses or enlarges */
    bool cpu_noted = false;
    mem_key_t key;
    guint cnt = 0;
    struct track_t {
        guint cnt;
        guint64 last; /* frame the track was last seen */
    };
    guint64 frame = 0; /* secondary frames of this stream */
    std::unordered_map<uint64_t, track_t> track_cnt;
    guint inflight = 0;
};

enum { S_IN, S_INTERVAL, S_REQUESTS, S_SUBMIT_FAILED, S_INFER_FAILED, S_PRE, S_PP, S_READ, S_N };
const char *const stat_names[S_N] = { "frames-in", "skipped-interval", "requests",
                                      "submit-failed", "infer-failed", "preprocess-errors",
                                      "postprocess-errors", "read-errors" };

struct Impl {
    const dxs_infer_ops_t *ops = nullptr;
    dxs_infer_t *h = nullptr;
    const dxs_model_info_t *info = nullptr;
    std::string mod_name;
    std::vector<cand_t> cands;
    dxs_pre_cfg_t cfg{};
    std::unique_ptr<dxs::Postproc> pp;
    uint32_t in_w = 0, in_h = 0;
    std::vector<dxpp_tensor_view_t> views; /* src task */
    dxs::Stats<S_N> stats{ stat_names };
    unsigned pp_warned = 0;
    std::atomic<GstClockTime> latency{ 0 }; /* reported in the LATENCY query */
    std::unordered_map<guint, stream_t> streams;
    dxs::Mutex h_lock; /* caps queries read cands while stop may unload */
    bool ready = false;
    bool vnpu_off = false; /* h_lock: a stream refused device frames, caps offer them no more */

    dxs::Mutex lock; /* everything below, and stream_t::inflight */
    dxs::Cond cond;
    std::deque<std::unique_ptr<item_t>> queue;
    std::vector<std::unique_ptr<item_t>> limbo;
    guint queued_bufs = 0, queue_limit = 8;
    std::unordered_map<uint64_t, std::unique_ptr<req_t>> by_seq;
    /* seqs finished and not yet taken by the src task, in the order they finished */
    std::deque<uint64_t> finished;
    gboolean pushing = FALSE; /* the src task pushes an item it took off the queue */
    std::unordered_map<dxs_path_t *, path_rec_t> paths;
    uint64_t seq = 0;
    gboolean flushing = TRUE;
    GstFlowReturn flow_ret = GST_FLOW_OK;
    /* EOS queued; flow_ret given to upstream, which then posts it */
    gboolean eos = FALSE, flow_returned = FALSE;
    int err_st = DXS_OK;
    std::string err_msg;
    gboolean err_posted = FALSE, err_done = FALSE;
    guint failures = 0; /* requests failed in a row, any stream */
};

/* secondary target snapshot: the chain does not read the meta after it */
struct target_t {
    dxs_recti_t crop{};
    bool has_crop = false;
    dxs_object_t *obj = nullptr;
    dxs_object_view_t view{};
    uint64_t track = 0;
};

} // namespace

struct _GstDxInfer {
    GstElement parent;
    GstPad *sinkpad, *srcpad;

    gchar *model_path, *backend, *library, *pp_params, *pre_library, *pre_config;
    gchar *pre_name;
    gchar *input_mean, *input_std; /* NULL: float32 inputs get pixel / 255 */
    DxInferMode mode;
    guint inference_id, pad_value, interval, min_w, min_h, max_failures;
    gboolean keep_ratio, attach;
    DxInferColor color;
    gint roi[4];
    gchar *bad_roi; /* rejected roi string, reported at start */
    gint target_class, target_infer_id;
    gint device_id; /* -1: every device */

    Impl *impl;
};

G_DEFINE_TYPE(GstDxInfer, gst_dxinfer, GST_TYPE_ELEMENT)

#define CAPS_STR                                                                            \
    "video/x-raw, format=(string){ I420, NV12, RGB, BGR, NV12_128C8 }; "                     \
    DXS_VIDEORAW_CAPS_STR "; "                                                               \
    GST_VIDEO_CAPS_MAKE_WITH_FEATURES(DXS_VNPU_CAPS_FEATURE, "NV12") "; "                    \
    GST_VIDEO_CAPS_MAKE_WITH_FEATURES("memory:DMABuf", "{ NV12, I420, RGB, BGR, DMA_DRM }") "; " \
    DXS_VIDEORAW_MEDIA_TYPE "(" DXS_VNPU_CAPS_FEATURE "), "                                  \
    "width=(int)[1,2147483647], height=(int)[1,2147483647], "                                \
    "framerate=(fraction)[0/1,2147483647/1]"
static GstStaticPadTemplate sink_template =
    GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS, GST_STATIC_CAPS(CAPS_STR));
static GstStaticPadTemplate src_template =
    GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(CAPS_STR));

static GType mode_get_type(void)
{
    static GType t = 0;
    static const GEnumValue v[] = {
        { MODE_PRIMARY, "Whole frame", "primary" },
        { MODE_SECONDARY, "Each object", "secondary" },
        { 0, nullptr, nullptr },
    };
    if (!t)
        t = g_enum_register_static("GstDxInferMode", v);
    return t;
}

static GType color_get_type(void)
{
    static GType t = 0;
    static const GEnumValue v[] = {
        { COLOR_RGB, "RGB", "rgb" },
        { COLOR_BGR, "BGR", "bgr" },
        { 0, nullptr, nullptr },
    };
    if (!t)
        t = g_enum_register_static("GstDxInferColorFormat", v);
    return t;
}

static const char *kind_name(uint32_t k)
{
    return k == DXS_IN_VNPU ? "vnpu" : k == DXS_IN_FD ? "fd" : "addr";
}

/* "uint8 [1,224,224,3]" for errors; "no input" when d is null */
static std::string desc_str(const dxs_tensor_desc_t *d)
{
    static const char *const names[] = { "none", "float32", "uint8", "int8", "uint16",
                                         "int16", "int32", "int64", "uint32", "uint64",
                                         "bbox", "face", "pose", "float16" };
    if (!d)
        return "no input";
    std::string s = d->dtype < G_N_ELEMENTS(names) ? names[d->dtype]
                                                   : "dtype " + std::to_string(d->dtype);
    s += " [";
    for (uint32_t i = 0; i < d->rank && i < DXS_TENSOR_MAX_RANK; i++)
        s += (i ? "," : "") + std::to_string(d->dims[i]);
    return s + "]";
}

static void post_status(GstDxInfer *self, int st, const char *msg)
{
    GError *e = nullptr;
    dxs_status_to_gerror(st, msg, &e);
    DXS_ELEMENT_POST(self, GST_MESSAGE_ERROR, e->domain, e->code, g_strdup(e->message),
                     g_strdup_printf("failed status=%d model='%s' backend=%s module='%s'", st,
                                     self->model_path ? self->model_path : "",
                                     self->backend ? self->backend : "auto",
                                     self->impl->mod_name.c_str()));
    g_error_free(e);
}

/* lock held */
static void set_error(GstDxInfer *self, int st, const char *msg)
{
    Impl *p = self->impl;
    if (!p->err_st) {
        p->err_st = st ? st : DXS_ERR_FAILED;
        p->err_msg = msg ? msg : "";
    }
    p->cond.notify_all();
}

/* lock held: counts a failed request; at max-consecutive-failures it is an error. FALSE then.
 * *first: the first failure after a success */
static bool count_failure(GstDxInfer *self, int st, const char *msg, bool *first)
{
    Impl *p = self->impl;
    *first = ++p->failures == 1;
    if (p->failures < self->max_failures)
        return true;
    set_error(self, st, msg);
    return false;
}

/* a failed request below max-consecutive-failures: the frame or object passes without results.
 * Only the first failure after a success is posted on the bus, the rest are logged. */
static void warn_failure(GstDxInfer *self, guint sid, uint64_t seq, item_t *it, bool primary,
                         const char *reason, bool first)
{
    if (primary && it->buf)
        dxs_buffer_get_frame_meta(it->buf.get())->flags |= DXS_FRAME_FLAG_NOT_INFERRED;
    if (!*reason)
        reason = "no reason given";
    const char *what = primary ? "frame" : "object";
    if (first)
        GST_ELEMENT_WARNING(self, RESOURCE, FAILED,
                            ("Stream %u: inference failed (%s); the %s passes without results",
                             sid, reason, what),
                            ("request failed stream=%u seq=%" G_GUINT64_FORMAT, sid, seq));
    else
        GST_WARNING_OBJECT(self, "request failed: %s passes without results stream=%u seq=%"
                           G_GUINT64_FORMAT " reason='%s'", what, sid, seq, reason);
}

static void fail(GstDxInfer *self, int st, const char *msg)
{
    std::lock_guard<dxs::Mutex> lk(self->impl->lock);
    set_error(self, st, msg);
}

/* bus text: a capitalized sentence, then the lowercase reason from a module or helper */
static std::string why(const char *what, const char *reason)
{
    return reason && *reason ? std::string(what) + ": " + reason : std::string(what);
}

/* lock held; unlocks. Posts the pending error once, from whichever thread sees it first.
 * Returns FLUSHING if a flush interrupted the wait for another thread's post. */
static GstFlowReturn post_error_unlock(GstDxInfer *self, std::unique_lock<dxs::Mutex> &lk)
{
    Impl *p = self->impl;
    GstFlowReturn ret = GST_FLOW_ERROR;
    if (!p->err_posted) {
        p->err_posted = TRUE;
        int st = p->err_st;
        std::string msg = p->err_msg;
        lk.unlock();
        post_status(self, st, msg.c_str());
        lk.lock();
        p->flow_ret = GST_FLOW_ERROR;
        p->err_done = TRUE;
        p->cond.notify_all();
    } else {
        /* our error must reach the bus before upstream sees FLOW_ERROR */
        p->cond.wait(lk, [p] { return p->err_done || p->flushing; });
        if (!p->err_done)
            ret = GST_FLOW_FLUSHING;
    }
    lk.unlock();
    return ret;
}

static void enqueue(GstDxInfer *self, item_t *it)
{
    Impl *p = self->impl;
    std::lock_guard<dxs::Mutex> lk(p->lock);
    p->queue.emplace_back(it);
    if (it->buf)
        p->queued_bufs++;
    p->cond.notify_all();
}

/* lock held: the request's token and stream slot are free again */
static void req_finish(Impl *p, const req_t *r)
{
    auto f = p->paths.find(r->path);
    if (f != p->paths.end() && f->second.out)
        f->second.out--;
    if (r->st && r->st->inflight)
        r->st->inflight--;
    p->cond.notify_all();
}

static void on_infer_event(void *user, dxs_infer_event_t ev, uint64_t seq,
                           const dxs_out_view_t *outs, int st, const char *msg) noexcept
{
    GstDxInfer *self = static_cast<GstDxInfer *>(user);
    Impl *p = self->impl;
    std::lock_guard<dxs::Mutex> lk(p->lock);
    auto f = p->by_seq.find(seq);
    if (f == p->by_seq.end() || f->second->state != REQ_PENDING)
        return;
    req_t *r = f->second.get();
    const gint64 took = g_get_monotonic_time() - r->t_submit;
    if (ev == DXS_INFER_DONE) {
        if (outs)
            r->outs.assign(outs, outs + p->info->num_outputs);
        r->state = REQ_DONE;
        p->failures = 0;
        GST_TRACE_OBJECT(self, "infer done seq=%" G_GUINT64_FORMAT " took=%" G_GINT64_FORMAT "us",
                         seq, took);
    } else {
        p->stats.add(S_INFER_FAILED);
        r->state = REQ_FAILED;
        r->why = msg ? msg : "";
        GST_DEBUG_OBJECT(self, "infer failed seq=%" G_GUINT64_FORMAT " status=%d reason='%s'", seq,
                         st, msg ? msg : "");
        /* the backend found the device hung: no use in more requests */
        if (st == DXS_ERR_TIMEOUT)
            set_error(self, st, why("Inference timeout", msg).c_str());
        else
            count_failure(self, st, why("Inference failed", msg).c_str(), &r->first);
    }
    p->finished.push_back(seq);
    p->cond.notify_all();
}

/* lock held. keep_sticky: a flush must not lose CAPS/TAG etc. that upstream will not resend.
 * Requests of dropped items stay in by_seq for drain(). */
static void drop_queue(GstDxInfer *self, gboolean keep_sticky)
{
    Impl *p = self->impl;
    while (!p->queue.empty()) {
        std::unique_ptr<item_t> &it = p->queue.front();
        GstEvent *ev = it->ev.get();
        if (keep_sticky && ev && GST_EVENT_IS_STICKY(ev) && GST_EVENT_TYPE(ev) != GST_EVENT_EOS &&
            GST_EVENT_TYPE(ev) != GST_EVENT_SEGMENT)
            gst_pad_store_sticky_event(self->srcpad, ev);
        for (req_t *r : it->reqs)
            r->it = nullptr;
        it->reqs.clear();
        if (it->pending) {
            it->dropped = true;
            p->limbo.push_back(std::move(it));
        }
        p->queue.pop_front();
    }
    p->queued_bufs = 0;
    p->cond.notify_all();
}

/* lock held, src task stopped, items dropped. Releases requests as they finish (the pending
 * ones may need those outputs back). The backend ends every request, a hung device's within X
 * (dxs_infer_ops.h). */
static void drain(GstDxInfer *self, std::unique_lock<dxs::Mutex> &lk)
{
    Impl *p = self->impl;
    for (;;) {
        std::vector<std::unique_ptr<req_t>> done;
        for (auto e = p->by_seq.begin(); e != p->by_seq.end();) {
            if (e->second->state != REQ_PENDING) {
                done.push_back(std::move(e->second));
                e = p->by_seq.erase(e);
            } else {
                ++e;
            }
        }
        p->finished.clear();
        if (!done.empty()) {
            lk.unlock();
            for (const auto &r : done)
                p->ops->release_output(r->path, r->token);
            lk.lock();
            for (const auto &r : done)
                req_finish(p, r.get());
            continue;
        }
        if (p->by_seq.empty())
            break;
        p->cond.wait(lk, [p] { return !p->finished.empty(); });
    }
}

static void src_loop(gpointer data) noexcept;

static bool flow_is_fatal(GstFlowReturn r)
{
    return r == GST_FLOW_NOT_LINKED || r < GST_FLOW_EOS;
}

static gboolean check_object(GstDxInfer *self, stream_t *st, const dxs_object_t *o, const gint *roi)
{
    if (self->target_class != -1 && o->label != self->target_class)
        return FALSE;
    if (self->target_infer_id != -1 &&
        o->inference_id != static_cast<uint32_t>(self->target_infer_id))
        return FALSE;
    if (roi[0] != -1 && (static_cast<int>(o->box.x1) < roi[0] ||
                         static_cast<int>(o->box.y1) < roi[1] ||
                         static_cast<int>(o->box.x2) > roi[2] ||
                         static_cast<int>(o->box.y2) > roi[3]))
        return FALSE;
    if (o->box.x2 - o->box.x1 < static_cast<float>(self->min_w) ||
        o->box.y2 - o->box.y1 < static_cast<float>(self->min_h))
        return FALSE;
    if (o->track_id == DXS_TRACK_ID_NONE)
        return st->cnt >= self->interval;
    auto it = st->track_cnt.find(o->track_id);
    const bool run = it == st->track_cnt.end() || it->second.cnt >= self->interval;
    st->track_cnt[o->track_id] = { run ? 0 : it->second.cnt + 1, st->frame };
    return run;
}

static void add_why(std::string *why, const std::string &r)
{
    if (why->find(r) != std::string::npos)
        return;
    if (!why->empty())
        *why += "; ";
    *why += r;
}

/* why: when set, collects "<preprocessor>: <reason>" for a refusal */
static bool cand_probe(const Impl *p, const cand_t &c, const dxs_src_frame_t &f,
                       std::string *why = nullptr)
{
    if (!(c.ops->src_mems & DXS_MEM_BIT(f.mem))) {
        if (why)
            add_why(why, c.name + ": does not read " + mem_name(f.mem) + " memory");
        return false;
    }
    std::string last;
    for (uint32_t k : KIND_ORDER) {
        char msg[DXS_MSG_LEN] = "";
        if ((c.kinds & DXS_IN_BIT(k)) && c.ops->probe(&f, &p->cfg, k, msg) == DXS_OK)
            return true;
        if (msg[0])
            last = msg;
    }
    if (why) {
        std::string r = last.empty() ? std::string("frame not taken") : last;
        add_why(why, r.compare(0, c.name.size() + 1, c.name + ":") == 0 ? r : c.name + ": " + r);
    }
    return false;
}

/* B: caps whose frames some candidate takes (new ref). Device memory follows the order too: a
 * VNPU frame is offered only when the first candidate taking it, or its host copy, takes it as
 * is; otherwise the decoder copies to host for the earlier one. With the vnpu backend vnpu
 * leads, so device frames stay on the device; with dxrt the host copy goes to libyuv etc. */
static GstCaps *filter_caps(GstDxInfer *self, GstCaps *caps, std::string *why = nullptr)
{
    Impl *p = self->impl;
    std::lock_guard<dxs::Mutex> hl(p->h_lock);
    if (!p->ready || !caps)
        return caps ? gst_caps_ref(caps) : nullptr;
    return mem_caps_filter(caps, [p, why](const dxs_src_frame_t &f) {
        if (f.mem == DXS_MEM_VNPU && p->vnpu_off)
            return false;
        dxs_src_frame_t host = f;
        host.mem = DXS_MEM_CPU;
        for (const cand_t &c : p->cands) {
            if (cand_probe(p, c, f, why))
                return true;
            if (f.mem == DXS_MEM_VNPU && cand_probe(p, c, host))
                return false;
        }
        return false;
    });
}

static bool reads_mem(GstDxInfer *self, uint32_t mem)
{
    Impl *p = self->impl;
    std::lock_guard<dxs::Mutex> hl(p->h_lock);
    if (!p->ready)
        return false;
    for (const cand_t &c : p->cands)
        if (c.ops->src_mems & DXS_MEM_BIT(mem))
            return true;
    return false;
}

/* lock held: frames waiting for the src task, twice the requests the open paths may have out */
static void update_queue_limit(Impl *p)
{
    guint depth = 0;
    for (const auto &e : p->paths)
        depth += e.second.depth;
    p->queue_limit = std::max(8u, 2 * depth);
}

/* E: waits for the stream's requests, then frees its preprocessor and path */
static bool teardown(GstDxInfer *self, stream_t *st)
{
    Impl *p = self->impl;
    {
        std::unique_lock<dxs::Mutex> lk(p->lock);
        /* a paused src task (downstream returned non-OK) finishes nothing: stop_streams does */
        p->cond.wait(lk, [p, st] {
            return st->inflight == 0 || p->flushing || p->err_st || p->flow_ret != GST_FLOW_OK;
        });
        if (st->inflight)
            return false;
        auto f = p->paths.find(st->path);
        if (f != p->paths.end() && !--f->second.refs) {
            p->paths.erase(f);
            update_queue_limit(p);
        }
    }
    st->cand->ops->destroy(st->pre);
    if (st->cpu)
        dxs_pre_libyuv.destroy(st->cpu);
    p->ops->close_path(st->path);
    GST_DEBUG_OBJECT(self, "path closed preprocessor=%s", st->cand->name.c_str());
    st->cand = nullptr;
    st->pre = nullptr;
    st->cpu = nullptr;
    st->path = nullptr;
    return true;
}

static void note(std::string &s, const std::string &name, const char *why)
{
    if (!s.empty())
        s += ", ";
    s += name + " (" + why + ")";
}

/* C: first candidate that probes, creates and opens a path for frames like f. With soft, a
 * failure is returned there instead of posted */
static bool setup(GstDxInfer *self, guint sid, stream_t *st, const dxs_src_frame_t *f,
                  std::string *soft = nullptr)
{
    Impl *p = self->impl;
    if (f->mem == DXS_MEM_VNPU && self->device_id >= 0 && p->mod_name == "vnpu" &&
        f->device != self->device_id) {
        /* a device frame is relayed only on its device */
        std::string m = "Stream " + std::to_string(sid) + " frames are on device " +
                        std::to_string(f->device) + " but device-id is " +
                        std::to_string(self->device_id);
        fail(self, DXS_ERR_INVALID, m.c_str());
        return false;
    }
    std::string skipped;
    bool warn = false;
    for (const cand_t &c : p->cands) {
        if (!(c.ops->src_mems & DXS_MEM_BIT(f->mem))) {
            note(skipped, c.name, (std::string("no ") + mem_name(f->mem) + " frames").c_str());
            continue;
        }
        std::string why;
        for (uint32_t kind : KIND_ORDER) {
            if (!(c.kinds & DXS_IN_BIT(kind)))
                continue;
            char msg[DXS_MSG_LEN] = "";
            int rc = c.ops->probe(f, &p->cfg, kind, msg);
            const char *step = "probe";
            dxs_pre_t *pre = nullptr;
            dxs_path_spec_t spec{};
            dxs_path_t *path = nullptr;
            uint32_t depth = 0;
            if (rc == DXS_OK) {
                step = "create";
                rc = c.ops->create(f, &p->cfg, kind, &pre, &spec, msg);
                if (rc != DXS_OK)
                    warn = true; /* probe said it would work */
            }
            if (rc == DXS_OK) {
                step = "open_path";
                rc = p->ops->open_path(p->h, kind, spec.size ? &spec : nullptr, &path, &depth,
                                       msg);
                if (rc != DXS_OK)
                    c.ops->destroy(pre);
            }
            if (rc != DXS_OK) {
                if (rc != DXS_ERR_FORMAT)
                    warn = true;
                if (!why.empty())
                    why += "; ";
                why += std::string(kind_name(kind)) + " " + step + ": " + msg;
                continue;
            }
            st->cand = &c;
            st->pre = pre;
            st->path = path;
            st->kind = kind;
            {
                std::lock_guard<dxs::Mutex> lk(p->lock);
                path_rec_t &rec = p->paths[path];
                rec.refs++;
                rec.depth = std::max(depth, 1u);
                update_queue_limit(p);
            }
            GST_INFO_OBJECT(self, "stream set up stream=%u preprocessor=%s input=%s depth=%u "
                            "format=%s size=%ux%u memory=%s skipped='%s'", sid, c.name.c_str(),
                            kind_name(kind), depth, mem_pix_name(f->format), f->width, f->height,
                            mem_name(f->mem), skipped.c_str());
            if (warn)
                GST_ELEMENT_WARNING(self, STREAM, FAILED,
                                    ("Stream %u uses preprocessor %s because: %s", sid,
                                     c.name.c_str(), skipped.c_str()),
                                    ("preprocessor fallback stream=%u used=%s failed='%s'", sid,
                                     c.name.c_str(), skipped.c_str()));
            return true;
        }
        note(skipped, c.name, why.empty() ? "no input kind" : why.c_str());
    }
    std::string m = "No preprocessor for stream " + std::to_string(sid) + " (" +
                    mem_pix_name(f->format) + " " + std::to_string(f->width) + "x" +
                    std::to_string(f->height) + " " + mem_name(f->mem) + "): " + skipped;
    if (soft)
        *soft = m;
    else
        fail(self, DXS_ERR_FORMAT, m.c_str());
    return false;
}

static bool ensure_setup(GstDxInfer *self, guint sid, stream_t *st, const mem_frame_t *mf,
                         std::string *soft = nullptr)
{
    const mem_key_t key = mem_key(mf);
    if (st->pre && !st->dirty && key == st->key)
        return true;
    if (st->pre && !teardown(self, st))
        return false;
    st->dirty = false;
    st->key = key;
    return setup(self, sid, st, &mf->f, soft);
}

/* lock held */
static bool stop_now(const Impl *p, const item_t *it)
{
    return p->flushing || p->err_st || p->flow_ret != GST_FLOW_OK || it->dropped;
}

static const char *pick_name(const GstDxInfer *self);

/* auto: libyuv may take a target of rga or gles */
static bool cpu_ok(GstDxInfer *self, const stream_t *st, const dxs_in_buf_t *in)
{
    return !pick_name(self) && (st->cand->name == "rga" || st->cand->name == "gles") &&
           in->kind == DXS_IN_ADDR && in->data && st->mc.mem != DXS_MEM_VNPU && !st->mc.modifier;
}

/* RGA3 and GLES enlarging miss the libyuv reference (DEC-10) */
static bool accel_enlarges(const Impl *p, const stream_t *st, const dxs_src_frame_t *f,
                           const dxs_recti_t *crop)
{
    if (st->cand->name != "rga" && st->cand->name != "gles")
        return false;
    const dxs_recti_t r = dxs_pre_crop(f, crop, &p->cfg, 1);
    const dxs_recti_t lb = dxs_letterbox_rect(static_cast<int>(p->cfg.width),
                                              static_cast<int>(p->cfg.height), r.w, r.h,
                                              p->cfg.keep_ratio != 0);
    return lb.w > r.w || lb.h > r.h;
}

/* auto: a target the accelerator refuses or enlarges is read by libyuv from the mapped frame */
static int run_on_cpu(GstDxInfer *self, stream_t *st, item_t *it, const target_t *t,
                      const dxs_pre_target_t *tg, const dxs_in_buf_t *in, dxs_placement_t *pl,
                      char msg[DXS_MSG_LEN])
{
    Impl *p = self->impl;
    mem_caps_t mc = st->mc;
    mc.mem = DXS_MEM_CPU;
    mem_frame_t cf;
    char why[DXS_MSG_LEN] = "";
    if (!mem_frame_import(it->buf.get(), &mc, &cf, why))
        return DXS_ERR_FORMAT;
    int rc = DXS_OK;
    if (!st->cpu) {
        dxs_path_spec_t spec{};
        rc = dxs_pre_libyuv.create(&cf.f, &p->cfg, DXS_IN_ADDR, &st->cpu, &spec, why);
    }
    if (rc == DXS_OK) {
        dxs_in_buf_t a = *in;
        a.kind = DXS_IN_ADDR;
        rc = dxs_pre_libyuv.run(st->cpu, &cf.f, t->has_crop ? &t->crop : nullptr, tg, &a,
                                pl, why);
    }
    mem_frame_release(&cf);
    if (rc != DXS_OK)
        return DXS_ERR_FORMAT;
    if (!st->cpu_noted) {
        st->cpu_noted = true;
        GST_INFO_OBJECT(self, "target on libyuv preprocessor=%s reason='%s'",
                        st->cand->name.c_str(), msg);
    } else {
        GST_DEBUG_OBJECT(self, "target on libyuv preprocessor=%s reason='%s'",
                         st->cand->name.c_str(), msg);
    }
    return DXS_OK;
}

/* D: one target. FALSE: stop the frame (flush, error). *sent: the request was submitted */
static bool run_target(GstDxInfer *self, guint sid, stream_t *st, item_t *it, mem_frame_t *mf,
                       const target_t *t, bool *claimed, bool *sent)
{
    Impl *p = self->impl;
    dxs_path_t *path = st->path;
    std::unique_lock<dxs::Mutex> lk(p->lock);
    path_rec_t *rec = &p->paths[path];
    p->cond.wait(lk, [p, it, rec] { return stop_now(p, it) || rec->out < rec->depth; });
    if (stop_now(p, it))
        return false;
    rec->out++;
    st->inflight++;
    lk.unlock();
    auto undo = [p, rec, st, &lk] {
        lk.lock();
        rec->out--;
        st->inflight--;
        p->cond.notify_all();
        lk.unlock();
    };

    char msg[DXS_MSG_LEN] = "";
    dxs_in_buf_t in{};
    int rc;
    /* AGAIN: the device's outputs are out, the src task releases them as they finish */
    while ((rc = p->ops->acquire_input(path, &in, msg)) == DXS_ERR_AGAIN) {
        lk.lock();
        const bool stop = stop_now(p, it);
        lk.unlock();
        if (stop) {
            undo();
            return false;
        }
    }
    if (rc != DXS_OK) {
        undo();
        fail(self, rc, why("Cannot get an inference input buffer", msg).c_str());
        return false;
    }
    if (mf->vnpu && !*claimed) {
        if (!dxs_vnpu_memory_claim(mf->vnpu)) {
            p->ops->cancel_input(path, in.token);
            undo();
            fail(self, DXS_ERR_FAILED,
                 "Device memory (" DXS_VNPU_CAPS_FEATURE ") frame has no relay left. "
                 "The decoder reserves one per dxinfer found downstream when it negotiates, so "
                 "dxinfers linked later or behind elements that do not forward queries cannot "
                 "share the frame; force system memory with a video/x-raw capsfilter after the "
                 "decoder");
            return false;
        }
        *claimed = true;
    }
    const dxs_pre_target_t tg = { sid, t->track, t->obj ? &t->view : nullptr };
    dxs_placement_t pl{};
    const dxs_recti_t *crop = t->has_crop ? &t->crop : nullptr;
    const bool cpu = cpu_ok(self, st, &in);
    if (cpu && accel_enlarges(p, st, &mf->f, crop)) {
        g_strlcpy(msg, "enlarging misses the libyuv reference", DXS_MSG_LEN);
        rc = DXS_ERR_FORMAT;
    } else {
        rc = st->cand->ops->run(st->pre, &mf->f, crop, &tg, &in, &pl, msg);
    }
    if (rc == DXS_ERR_FORMAT && cpu)
        rc = run_on_cpu(self, st, it, t, &tg, &in, &pl, msg);
    if (rc != DXS_OK) {
        p->ops->cancel_input(path, in.token);
        undo();
        if (rc != DXS_ERR_FORMAT) {
            fail(self, rc, why("Preprocessing failed", msg).c_str());
            return false;
        }
        GST_DEBUG_OBJECT(self, "preprocess failed stream=%u reason='%s'", sid, msg);
        if (p->stats.add(S_PRE) == 0)
            GST_ELEMENT_WARNING(self, STREAM, FAILED,
                                ("Preprocessing failed; the target passes without results"),
                                ("preprocess failed stream=%u preprocessor=%s reason='%s'", sid,
                                 st->cand->name.c_str(), msg));
        return true;
    }

    lk.lock();
    if (stop_now(p, it)) {
        lk.unlock();
        p->ops->cancel_input(path, in.token);
        undo();
        return false;
    }
    req_t *r = new req_t();
    r->seq = ++p->seq;
    r->token = in.token;
    r->path = path;
    r->it = it;
    r->st = st;
    r->sid = sid;
    r->obj = t->obj;
    r->pl = pl;
    r->t_submit = g_get_monotonic_time();
    p->by_seq[r->seq].reset(r);
    it->reqs.push_back(r);
    p->cond.notify_all();
    const uint64_t seq = r->seq;
    const unsigned inflight = st->inflight;
    lk.unlock();

    /* AGAIN: the device is busy (one completion or 100 ms waited); again until stop or flush */
    bool stop = false;
    while ((rc = p->ops->submit(path, in.token, seq, msg)) == DXS_ERR_AGAIN) {
        lk.lock();
        stop = stop_now(p, it);
        lk.unlock();
        if (stop)
            break;
    }
    if (rc == DXS_OK) {
        p->stats.add(S_REQUESTS);
        GST_TRACE_OBJECT(self, "submitted seq=%" G_GUINT64_FORMAT " stream=%u inflight=%u", seq, sid,
                         inflight);
        *sent = true;
        return true;
    }
    p->ops->cancel_input(path, in.token);
    if (!stop)
        p->stats.add(S_SUBMIT_FAILED);
    lk.lock();
    auto pos = std::find(it->reqs.begin(), it->reqs.end(), r);
    if (pos != it->reqs.end())
        it->reqs.erase(pos);
    p->by_seq.erase(seq);
    rec->out--;
    st->inflight--;
    p->cond.notify_all();
    GST_DEBUG_OBJECT(self, "submit failed seq=%" G_GUINT64_FORMAT " status=%d reason='%s'", seq, rc,
                     msg);
    if (stop)
        return false;
    bool first;
    if (!count_failure(self, rc, why("Cannot submit the inference request", msg).c_str(), &first))
        return false;
    const bool dropped = it->dropped;
    lk.unlock();
    if (!dropped)
        warn_failure(self, sid, seq, it, !t->obj, msg, first);
    return true;
}

/* TRUE: a request was submitted for the frame */
static bool process_frame(GstDxInfer *self, guint sid, stream_t *st, dxs_frame_t *f, item_t *it)
{
    Impl *p = self->impl;
    if (self->mode == MODE_PRIMARY && st->cnt < self->interval) {
        p->stats.add(S_INTERVAL);
        st->cnt++;
        return false;
    }
    const gint fw = GST_VIDEO_INFO_WIDTH(&st->mc.info), fh = GST_VIDEO_INFO_HEIGHT(&st->mc.info);
    gint roi[4] = { -1, -1, -1, -1 };
    if (self->roi[0] != -1) {
        roi[0] = std::max(self->roi[0], 0);
        roi[1] = std::max(self->roi[1], 0);
        roi[2] = std::min(self->roi[2], fw);
        roi[3] = std::min(self->roi[3], fh);
        if (roi[2] <= roi[0] || roi[3] <= roi[1]) {
            GST_DEBUG_OBJECT(self, "frame skipped: roi outside frame stream=%u", sid);
            if (p->stats.add(S_PRE) == 0)
                GST_ELEMENT_WARNING(self, STREAM, FAILED,
                                    ("The roi lies outside the frame; frames pass without results"),
                                    ("roi outside frame roi=%d,%d,%d,%d size=%dx%d",
                                     self->roi[0], self->roi[1], self->roi[2], self->roi[3], fw,
                                     fh));
            return false;
        }
    }
    std::vector<target_t> targets;
    if (self->mode == MODE_PRIMARY) {
        st->cnt = 0;
        targets.emplace_back(); /* cfg crop: the roi */
    } else {
        /* a track missing for more than interval + 1 frames (frame - last = missing + 1) is forgotten */
        const guint64 forget = std::min(static_cast<guint64>(self->interval) + 2, kTrackForgetMaxFrames);
        st->frame++;
        for (auto t = st->track_cnt.begin(); t != st->track_cnt.end();)
            t = st->frame - t->second.last > forget ? st->track_cnt.erase(t) : std::next(t);
        for (uint32_t i = 0; i < dxs_frame_get_num_objects(f); i++) {
            dxs_object_t *o = dxs_frame_get_object(f, i);
            if (!check_object(self, st, o, roi))
                continue;
            int x1 = std::max(static_cast<int>(o->box.x1), 0);
            int y1 = std::max(static_cast<int>(o->box.y1), 0);
            int x2 = std::min(static_cast<int>(o->box.x2), fw);
            int y2 = std::min(static_cast<int>(o->box.y2), fh);
            if (x2 <= x1 || y2 <= y1) {
                GST_DEBUG_OBJECT(self, "object skipped: nothing to crop stream=%u box=%.1f,%.1f,"
                                 "%.1f,%.1f size=%dx%d", sid, o->box.x1, o->box.y1, o->box.x2,
                                 o->box.y2, fw, fh);
                if (p->stats.add(S_PRE) == 0)
                    GST_ELEMENT_WARNING(self, STREAM, FAILED,
                                        ("Objects of zero size or outside the frame pass without "
                                         "results"),
                                        ("object skipped stream=%u box=%.1f,%.1f,%.1f,%.1f "
                                         "size=%dx%d", sid, o->box.x1, o->box.y1, o->box.x2,
                                         o->box.y2, fw, fh));
                continue;
            }
            target_t t;
            t.crop = dxs_recti_t{ x1, y1, x2 - x1, y2 - y1 };
            t.has_crop = true;
            t.obj = o;
            t.view.struct_size = sizeof t.view;
            t.view.box = dxs_rect_t{ o->box.x1, o->box.y1, o->box.x2, o->box.y2 };
            t.view.score = o->confidence;
            t.view.label = o->label;
            t.track = o->track_id;
            targets.push_back(t);
        }
        st->cnt = st->cnt < self->interval ? st->cnt + 1 : 0;
    }
    if (targets.empty())
        return false;
    mem_frame_t mf;
    char msg[DXS_MSG_LEN] = "";
    mem_caps_t mc = st->mc;
    if (st->map_cpu)
        mc.mem = DXS_MEM_CPU;
    if (!mem_frame_import(it->buf.get(), &mc, &mf, msg)) {
        /* tiled caps in system memory fail every frame; a frame unlike its caps fails only itself */
        if (st->mc.modifier) {
            fail(self, DXS_ERR_FORMAT, why("Cannot read the frame", msg).c_str());
            return false;
        }
        p->stats.add(S_READ);
        GST_DEBUG_OBJECT(self, "frame skipped: not readable stream=%u pts=%" GST_TIME_FORMAT
                         " size=%" G_GSIZE_FORMAT " reason='%s'", sid,
                         GST_TIME_ARGS(GST_BUFFER_PTS(it->buf.get())),
                         gst_buffer_get_size(it->buf.get()), msg);
        if (!st->read_warned) {
            st->read_warned = true;
            GST_ELEMENT_WARNING(self, STREAM, FAILED,
                                ("Frames that cannot be read pass without results"),
                                ("stream=%u: %s", sid, msg));
        }
        return false;
    }
    bool sent = false;
    bool ready;
    if (mf.f.mem == DXS_MEM_DMABUF && (!mf.f.modifier || mem_is_sand(mf.f.modifier)) &&
        !st->map_cpu) {
        /* B-7: caps were agreed on fds; a preprocessor that refuses them at create leaves the
         * linear (or detiled SAND) frame to the CPU ones */
        std::string why_fd;
        ready = ensure_setup(self, sid, st, &mf, &why_fd);
        if (!ready && !why_fd.empty()) {
            mem_frame_release(&mf);
            st->map_cpu = true;
            st->dirty = true;
            mc.mem = DXS_MEM_CPU;
            if (!mem_frame_import(it->buf.get(), &mc, &mf, msg)) {
                fail(self, DXS_ERR_FORMAT, why(why_fd.c_str(), msg).c_str());
                return false;
            }
            GST_ELEMENT_WARNING(self, STREAM, FAILED,
                                ("Stream %u frames are read by the CPU: no preprocessor "
                                 "takes them as dmabufs", sid),
                                ("dmabuf fallback stream=%u reason='%s'", sid, why_fd.c_str()));
            ready = ensure_setup(self, sid, st, &mf);
        }
    } else if (mf.f.mem == DXS_MEM_VNPU) {
        /* B-7: device frames cannot be mapped. The refused ones pass without results while
         * upstream renegotiates to system memory */
        std::string why_dev;
        ready = !st->vnpu_off && ensure_setup(self, sid, st, &mf, &why_dev);
        if (!ready && !st->vnpu_off && !why_dev.empty()) {
            st->vnpu_off = true;
            {
                std::lock_guard<dxs::Mutex> hl(p->h_lock);
                p->vnpu_off = true;
            }
            GST_ELEMENT_WARNING(self, STREAM, FAILED,
                                ("Stream %u asks for system memory: no preprocessor takes its "
                                 "device frames, which pass without results until then", sid),
                                ("vnpu fallback stream=%u reason='%s'", sid, why_dev.c_str()));
            gst_pad_push_event(self->sinkpad, gst_event_new_reconfigure());
        }
    } else {
        ready = ensure_setup(self, sid, st, &mf);
    }
    if (ready) {
        bool claimed = false;
        for (const target_t &t : targets)
            if (!run_target(self, sid, st, it, &mf, &t, &claimed, &sent))
                break;
    }
    mem_frame_release(&mf);
    return sent;
}

static GstFlowReturn dxinfer_chain(GstPad *pad, GstObject *parent, GstBuffer *buf) noexcept
{
    GstDxInfer *self = GST_DXINFER(parent);
    Impl *p = self->impl;
    if (!gst_pad_has_current_caps(pad)) {
        GST_DEBUG_OBJECT(self, "buffer refused: caps not negotiated pts=%" GST_TIME_FORMAT,
                         GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        gst_buffer_unref(buf);
        return GST_FLOW_NOT_NEGOTIATED;
    }
    std::unique_lock<dxs::Mutex> lk(p->lock);
    /* bound frames waiting for the src task, including ones with nothing to infer */
    p->cond.wait(lk, [p] {
        return p->flushing || p->err_st || p->flow_ret != GST_FLOW_OK ||
               p->queued_bufs < p->queue_limit;
    });
    GstFlowReturn ret = p->flushing ? GST_FLOW_FLUSHING : p->flow_ret;
    if (ret == GST_FLOW_OK && p->err_st) {
        ret = post_error_unlock(self, lk);
    } else {
        p->flow_returned = p->flow_returned || ret != GST_FLOW_OK;
        lk.unlock();
    }
    if (ret != GST_FLOW_OK) {
        gst_buffer_unref(buf);
        return ret;
    }
    p->stats.add(S_IN);
    buf = gst_buffer_make_writable(buf);
    dxs_frame_t *f = dxs_buffer_get_or_add_frame_meta(buf);
    const guint sid = f->stream_id;
    stream_t *st = &p->streams[sid];
    GST_LOG_OBJECT(self, "frame in stream=%u pts=%" GST_TIME_FORMAT " objects=%u", sid,
                   GST_TIME_ARGS(GST_BUFFER_PTS(buf)), dxs_frame_get_num_objects(f));
    item_t *it = new item_t();
    it->buf.reset(buf);
    it->pending = 1;
    it->t_in = g_get_monotonic_time();
    enqueue(self, it);
    bool sent = false;
    if (st->has_caps)
        sent = process_frame(self, sid, st, f, it);
    else {
        GST_DEBUG_OBJECT(self, "frame skipped: no caps stream=%u", sid);
        if (p->stats.add(S_PRE) == 0)
            GST_ELEMENT_WARNING(self, STREAM, FAILED,
                                ("Frames of a stream without caps pass without results"),
                                ("no caps stream=%u", sid));
    }
    /* still held (pending): the src task does not touch the frame meta of an unsent frame */
    if (self->mode == MODE_PRIMARY && !sent)
        f->flags |= DXS_FRAME_FLAG_NOT_INFERRED;
    lk.lock();
    it->pending--;
    if (it->dropped)
        p->limbo.erase(std::remove_if(p->limbo.begin(), p->limbo.end(),
                                      [it](const std::unique_ptr<item_t> &l) {
                                          return l.get() == it;
                                      }),
                       p->limbo.end());
    p->cond.notify_all();
    return GST_FLOW_OK;
}

static void set_stream_caps(GstDxInfer *self, guint sid, GstCaps *caps)
{
    mem_caps_t mc;
    char msg[DXS_MSG_LEN] = "";
    if (!mem_caps_parse(caps, &mc, msg)) {
        GST_DEBUG_OBJECT(self, "caps refused stream=%u caps=%" GST_PTR_FORMAT " reason='%s'", sid,
                         caps, msg);
        fail(self, DXS_ERR_FORMAT, why("Cannot use the stream caps", msg).c_str());
        return;
    }
    stream_t *st = &self->impl->streams[sid];
    st->mc = mc;
    st->has_caps = true;
    st->dirty = true;
    st->map_cpu = false;
    st->vnpu_off = false;
    GST_DEBUG_OBJECT(self, "caps set stream=%u caps=%" GST_PTR_FORMAT, sid, caps);
}

/* a stream's EOS: frees its preprocessor, path and counts once its requests are done. The caps
 * stay: a flushing seek restarts the stream without resending them. */
static void release_stream(GstDxInfer *self, guint sid)
{
    auto e = self->impl->streams.find(sid);
    if (e == self->impl->streams.end())
        return;
    stream_t &st = e->second;
    if (st.pre && !teardown(self, &st))
        return;
    const mem_caps_t mc = st.mc;
    const bool has_caps = st.has_caps;
    st = stream_t();
    st.mc = mc;
    st.has_caps = has_caps;
    GST_DEBUG_OBJECT(self, "stream released stream=%u", sid);
}

static gboolean dxinfer_sink_event(GstPad *pad, GstObject *parent, GstEvent *ev) noexcept
{
    (void)pad;
    GstDxInfer *self = GST_DXINFER(parent);
    Impl *p = self->impl;
    switch (GST_EVENT_TYPE(ev)) {
    case GST_EVENT_FLUSH_START: {
        GST_DEBUG_OBJECT(self, "flush start");
        {
            std::lock_guard<dxs::Mutex> lk(p->lock);
            p->flushing = TRUE;
            p->cond.notify_all();
        }
        gboolean ok = gst_pad_push_event(self->srcpad, ev);
        gst_pad_pause_task(self->srcpad);
        return ok;
    }
    case GST_EVENT_FLUSH_STOP: {
        /* the src task must not push a dequeued buffer after FLUSH_STOP dropped the segment
         * downstream: stop it (waits for a push in progress) before clearing the queue */
        {
            std::lock_guard<dxs::Mutex> lk(p->lock);
            p->flushing = TRUE;
            p->cond.notify_all();
        }
        gst_pad_pause_task(self->srcpad);
        {
            std::unique_lock<dxs::Mutex> lk(p->lock);
            drop_queue(self, TRUE);
            drain(self, lk);
            p->flushing = FALSE;
            p->flow_ret = GST_FLOW_OK;
            p->eos = p->flow_returned = FALSE;
        }
        for (auto &e : p->streams) {
            e.second.cnt = 0;
            e.second.track_cnt.clear();
            e.second.frame = 0;
        }
        GST_DEBUG_OBJECT(self, "flush stop");
        gboolean ok = gst_pad_push_event(self->srcpad, ev);
        return gst_pad_start_task(self->srcpad, src_loop, self, nullptr) && ok;
    }
    case GST_EVENT_CAPS: {
        GstCaps *caps;
        gst_event_parse_caps(ev, &caps);
        if (!dxs_caps_is_videoraw(caps))
            set_stream_caps(self, 0, caps);
        break;
    }
    case GST_EVENT_CUSTOM_DOWNSTREAM:
        if (dxs_event_is_wrapped(ev)) {
            gint sid = 0;
            GstEvent *inner = dxs_event_unwrap(gst_event_ref(ev), &sid);
            if (inner && GST_EVENT_TYPE(inner) == GST_EVENT_CAPS) {
                GstCaps *caps;
                gst_event_parse_caps(inner, &caps);
                set_stream_caps(self, static_cast<guint>(sid), caps);
            } else if (inner && GST_EVENT_TYPE(inner) == GST_EVENT_EOS) {
                release_stream(self, static_cast<guint>(sid));
            }
            if (inner)
                gst_event_unref(inner);
        }
        break;
    default:
        break;
    }
    if (!GST_EVENT_IS_SERIALIZED(ev))
        return gst_pad_push_event(self->srcpad, ev);
    if (GST_EVENT_TYPE(ev) == GST_EVENT_EOS) {
        GstFlowReturn lost;
        {
            std::lock_guard<dxs::Mutex> lk(p->lock);
            p->eos = TRUE;
            lost = p->err_posted || p->flow_returned ? GST_FLOW_OK : p->flow_ret;
        }
        GST_DEBUG_OBJECT(self, "eos received");
        if (flow_is_fatal(lost)) {
            GST_DEBUG_OBJECT(self, "eos refused: downstream failed flow=%s",
                             gst_flow_get_name(lost));
            GST_ELEMENT_FLOW_ERROR(self, lost);
            gst_event_unref(ev);
            return FALSE;
        }
    }
    item_t *it = new item_t();
    it->ev.reset(ev);
    enqueue(self, it);
    return TRUE;
}

/* p->views must hold the views of r */
static void attach(GstDxInfer *self, item_t *it, const req_t *r)
{
    Impl *p = self->impl;
    dxs_frame_t *f = dxs_buffer_get_frame_meta(it->buf.get());
    for (uint32_t j = 0; j < p->views.size(); j++) {
        const dxpp_tensor_view_t *v = &p->views[j];
        size_t elem = p->info->outputs[j].elem_size;
        if (v->rank == 0)
            continue;
        size_t row = static_cast<size_t>(v->dims[v->rank - 1]) * elem, n = 1;
        for (uint32_t k = 0; k + 1 < v->rank; k++)
            n *= v->dims[k];
        if (n * row == 0)
            continue;
        gboolean dense = v->strides[v->rank - 1] == elem;
        for (uint32_t k = 0; dense && k + 1 < v->rank; k++)
            dense = v->strides[k] == static_cast<size_t>(v->dims[k + 1]) * v->strides[k + 1];
        std::unique_ptr<uint8_t[]> tmp;
        const void *data = v->data;
        if (!dense) {
            /* innermost axis is assumed contiguous */
            tmp.reset(new uint8_t[n * row]);
            for (size_t i = 0; i < n; i++) {
                size_t off = 0, rem = i;
                for (int k = static_cast<int>(v->rank) - 2; k >= 0; k--) {
                    off += (rem % v->dims[k]) * v->strides[k];
                    rem /= v->dims[k];
                }
                std::memcpy(tmp.get() + i * row, static_cast<const uint8_t *>(data) + off, row);
            }
            data = tmp.get();
        }
        if (r->obj)
            dxs_object_add_tensor(r->obj, self->inference_id, v->name, v->dtype, v->dims,
                                  v->rank, data, n * row);
        else
            dxs_frame_add_tensor(f, self->inference_id, v->name, v->dtype, v->dims, v->rank,
                                 data, n * row);
    }
}

/* p->views must hold the views of r. A failed frame keeps flowing without results; a result of
 * another ABI version stops the stream. */
static void postprocess(GstDxInfer *self, item_t *it, const req_t *r)
{
    Impl *p = self->impl;
    std::string err;
    bool fatal;
    const dxpp_result_view_t *res = p->pp->process(
        p->views.data(), static_cast<uint32_t>(p->views.size()), err, fatal);
    if (fatal) {
        fail(self, DXS_ERR_FAILED, why("Postprocess library is incompatible", err.c_str()).c_str());
        return;
    }
    if (!res) {
        GST_DEBUG_OBJECT(self, "postprocess failed seq=%" G_GUINT64_FORMAT " reason='%s'", r->seq,
                         err.c_str());
        if (p->stats.add(S_PP) == 0)
            GST_ELEMENT_WARNING(self, STREAM, FAILED,
                                ("Postprocessing failed; the frame passes without results"),
                                ("postprocess failed seq=%" G_GUINT64_FORMAT " reason='%s'",
                                 r->seq, err.c_str()));
        if (!r->obj)
            dxs_buffer_get_frame_meta(it->buf.get())->flags |= DXS_FRAME_FLAG_NOT_INFERRED;
        return;
    }
    unsigned warn = pp_write(res, &r->pl, p->in_w, p->in_h, self->inference_id,
                             dxs_buffer_get_frame_meta(it->buf.get()), r->obj);
    unsigned fresh = warn & ~p->pp_warned;
    p->pp_warned |= warn;
    if (fresh & PP_WARN_MAPS_IGNORED)
        GST_WARNING_OBJECT(self, "secondary postprocess returned maps; ignored");
    if (fresh & PP_WARN_FRAME_MASK)
        GST_WARNING_OBJECT(self, "frame-level mask map has no Meta slot; ignored");
    if (fresh & PP_WARN_FRAME_FEATURE)
        GST_WARNING_OBJECT(self, "frame-level feature has no Meta slot; ignored");
    if (fresh & PP_WARN_META_FAILED)
        GST_WARNING_OBJECT(self, "some postprocess results could not be stored in Meta");
    if (fresh & PP_WARN_DUP_ID)
        GST_ELEMENT_WARNING(self, STREAM, FAILED,
                            ("Another dxinfer already wrote attributes with inference-id %u; give "
                             "each dxinfer a different inference-id", self->inference_id),
                            (nullptr));
}

static void handle_result(GstDxInfer *self, item_t *it, const req_t *r)
{
    Impl *p = self->impl;
    if (r->state == REQ_FAILED)
        warn_failure(self, r->sid, r->seq, it, !r->obj, r->why.c_str(), r->first);
    if (r->state != REQ_DONE || !it->buf || (!self->attach && !p->pp))
        return;
    pp_views(p->info, r->outs.data(), p->views);
    if (self->attach)
        attach(self, it, r);
    if (p->pp)
        postprocess(self, it, r);
}

/* Raises the reported latency when frames take longer than announced, so live sinks
 * schedule them in time; never lowered while running. */
static void update_latency(GstDxInfer *self, const item_t *it)
{
    Impl *p = self->impl;
    GstClockTime took = static_cast<GstClockTime>(g_get_monotonic_time() - it->t_in) * GST_USECOND;
    GstClockTime cur = p->latency.load();
    if (took <= cur)
        return;
    GstClockTime want = gst_util_uint64_scale_round(took, 5, 4) / GST_MSECOND * GST_MSECOND +
                        GST_MSECOND;
    p->latency = want;
    GST_INFO_OBJECT(self, "latency raised latency=%" GST_TIME_FORMAT " took=%" GST_TIME_FORMAT,
                    GST_TIME_ARGS(want), GST_TIME_ARGS(took));
    gst_element_post_message(GST_ELEMENT(self), gst_message_new_latency(GST_OBJECT(self)));
}

static gboolean caps_query(GstDxInfer *self, GstPad *pad, GstObject *parent, GstQuery *q)
{
    if (GST_QUERY_TYPE(q) == GST_QUERY_ACCEPT_CAPS) {
        GstCaps *caps;
        gst_query_parse_accept_caps(q, &caps);
        /* fixed caps are what upstream is about to send: their refusal ends negotiation, so say
         * why; open caps are probes */
        const bool fixed = caps && gst_caps_is_fixed(caps);
        std::string why;
        GstCaps *ok = filter_caps(self, caps, fixed ? &why : nullptr);
        const bool empty = !ok || gst_caps_is_empty(ok);
        if (ok)
            gst_caps_unref(ok);
        if (empty && fixed) {
            GST_WARNING_OBJECT(self, "caps refused: no preprocessor takes them caps=%" GST_PTR_FORMAT
                               " reason='%s'", caps,
                               why.empty() ? "memory or format not supported" : why.c_str());
            gst_query_set_accept_caps_result(q, FALSE);
            return TRUE;
        }
        if (empty) {
            GST_DEBUG_OBJECT(self, "caps refused: no preprocessor takes them caps=%" GST_PTR_FORMAT,
                             caps);
            gst_query_set_accept_caps_result(q, FALSE);
            return TRUE;
        }
        return gst_pad_query_default(pad, parent, q);
    }
    if (!gst_pad_query_default(pad, parent, q))
        return FALSE;
    GstCaps *caps;
    gst_query_parse_caps_result(q, &caps);
    caps = filter_caps(self, caps);
    gst_query_set_caps_result(q, caps);
    if (caps)
        gst_caps_unref(caps);
    return TRUE;
}

static gboolean dxinfer_sink_query(GstPad *pad, GstObject *parent, GstQuery *q) noexcept
{
    GstDxInfer *self = GST_DXINFER(parent);
    if (GST_QUERY_TYPE(q) == GST_QUERY_CAPS || GST_QUERY_TYPE(q) == GST_QUERY_ACCEPT_CAPS)
        return caps_query(self, pad, parent, q);
    if (dxs_stream_caps_query_is(q)) {
        gint sid;
        GstCaps *caps;
        dxs_stream_caps_query_parse(q, &sid, &caps);
        if (!caps)
            return FALSE;
        GstCaps *ok = filter_caps(self, caps);
        GST_DEBUG_OBJECT(self, "stream caps query stream=%d caps=%" GST_PTR_FORMAT
                         " result=%" GST_PTR_FORMAT, sid, caps, ok);
        dxs_stream_caps_query_set_caps(q, ok);
        gst_caps_unref(ok);
        gst_caps_unref(caps);
        /* later dxinfers narrow it further */
        gst_pad_peer_query(self->srcpad, q);
        return TRUE;
    }
    if (GST_QUERY_TYPE(q) == GST_QUERY_ALLOCATION) {
        GstCaps *caps = nullptr;
        gst_query_parse_allocation(q, &caps, nullptr);
        gboolean ok = gst_pad_peer_query(self->srcpad, q);
        /* decoders (vah264dec) offer DMABuf only with GstVideoMeta; the memory adapter reads
         * it, and the CPU detile needs it for SAND plane offsets. Not for system memory:
         * downstream may not read videometa on padded frames. */
        if (mem_caps_is_dmabuf(caps) &&
            (reads_mem(self, DXS_MEM_DMABUF) || reads_mem(self, DXS_MEM_CPU))) {
            if (!gst_query_find_allocation_meta(q, GST_VIDEO_META_API_TYPE, nullptr))
                gst_query_add_allocation_meta(q, GST_VIDEO_META_API_TYPE, nullptr);
            ok = TRUE;
        }
        return ok;
    }
    if (GST_QUERY_TYPE(q) == GST_QUERY_DRAIN) {
        /* every accepted frame goes out first. A flush, stop, error (the backend ends a hung
         * device's requests with DXS_ERR_TIMEOUT) or failed push ends the wait */
        Impl *p = self->impl;
        std::unique_lock<dxs::Mutex> lk(p->lock);
        p->cond.wait(lk, [p] {
            return p->flushing || p->err_st || p->flow_ret != GST_FLOW_OK ||
                   (p->queue.empty() && !p->pushing);
        });
        const bool drained = !p->flushing && !p->err_st && p->flow_ret == GST_FLOW_OK;
        lk.unlock();
        GST_DEBUG_OBJECT(self, "drain query %s", drained ? "drained" : "interrupted");
        return drained && gst_pad_peer_query(self->srcpad, q);
    }
    if (dxs_vnpu_consumers_query_is(q)) {
        if (reads_mem(self, DXS_MEM_VNPU))
            dxs_vnpu_consumers_query_add(q, self->impl->mod_name == "vnpu" ? self->device_id : -1);
        gst_pad_peer_query(self->srcpad, q);
        /* unanswered, so a tee asks its other branches too */
        return FALSE;
    }
    return gst_pad_query_default(pad, parent, q);
}

static gboolean dxinfer_src_query(GstPad *pad, GstObject *parent, GstQuery *q) noexcept
{
    GstDxInfer *self = GST_DXINFER(parent);
    if (GST_QUERY_TYPE(q) == GST_QUERY_CAPS || GST_QUERY_TYPE(q) == GST_QUERY_ACCEPT_CAPS)
        return caps_query(self, pad, parent, q);
    if (GST_QUERY_TYPE(q) != GST_QUERY_LATENCY)
        return gst_pad_query_default(pad, parent, q);
    if (!gst_pad_peer_query(self->sinkpad, q))
        return FALSE;
    gboolean live;
    GstClockTime min, max;
    gst_query_parse_latency(q, &live, &min, &max);
    GstClockTime own = self->impl->latency.load();
    min += own;
    if (GST_CLOCK_TIME_IS_VALID(max))
        max += own;
    GST_DEBUG_OBJECT(self, "latency query live=%d own=%" GST_TIME_FORMAT " min=%" GST_TIME_FORMAT,
                     live, GST_TIME_ARGS(own), GST_TIME_ARGS(min));
    gst_query_set_latency(q, live, min, max);
    return TRUE;
}

/* Takes each request's result as it finishes, of any item (outputs released right away), and
 * pushes the head item once its requests are done and the chain is done with it. */
static void src_loop(gpointer data) noexcept
{
    GstDxInfer *self = static_cast<GstDxInfer *>(data);
    Impl *p = self->impl;
    GstFlowReturn ret = GST_FLOW_OK;
    bool lost = false;
    std::unique_lock<dxs::Mutex> lk(p->lock);
    for (;;) {
        if (p->flushing)
            break;
        if (p->err_st) {
            post_error_unlock(self, lk);
            gst_pad_pause_task(self->srcpad);
            return;
        }
        if (!p->finished.empty()) {
            /* results are taken in the order they finish, not in frame order: a device's
             * outputs held for frames queued behind another device's would stall it */
            const uint64_t seq = p->finished.front();
            p->finished.pop_front();
            auto f = p->by_seq.find(seq);
            if (f == p->by_seq.end())
                continue;
            std::unique_ptr<req_t> owned = std::move(f->second);
            p->by_seq.erase(f);
            req_t *r = owned.get();
            item_t *it = r->it;
            if (it) {
                auto pos = std::find(it->reqs.begin(), it->reqs.end(), r);
                if (pos != it->reqs.end())
                    it->reqs.erase(pos);
            }
            lk.unlock();
            GST_TRACE_OBJECT(self, "result taken seq=%" G_GUINT64_FORMAT " state=%d frame=%s", seq,
                             r->state, it ? "queued" : "dropped");
            if (it)
                handle_result(self, it, r);
            p->ops->release_output(r->path, r->token);
            lk.lock();
            req_finish(p, r);
            continue;
        }
        if (p->queue.empty()) {
            p->cond.wait(lk);
            continue;
        }
        item_t *it = p->queue.front().get();
        if (!it->reqs.empty()) {
            /* still pending: a finished one would be in p->finished */
            /* the backend ends it, a hung device's within X (dxs_infer_ops.h) */
            req_t *r = it->reqs.front();
            p->cond.wait(lk, [p, it, r] {
                return p->flushing || p->err_st || !p->finished.empty() || p->queue.empty() ||
                       p->queue.front().get() != it || it->reqs.empty() ||
                       it->reqs.front() != r;
            });
            continue;
        }
        if (it->pending) {
            p->cond.wait(lk);
            continue;
        }
        std::unique_ptr<item_t> owned = std::move(p->queue.front());
        p->queue.pop_front();
        if (it->buf)
            p->queued_bufs--;
        /* downstream is at EOS: drop frames, keep pushing serialized events (EOS) */
        const bool drop = p->flow_ret == GST_FLOW_EOS;
        p->pushing = TRUE;
        p->cond.notify_all();
        lk.unlock();
        if (it->buf && drop) {
            GST_LOG_OBJECT(self, "frame dropped after downstream EOS");
        } else if (it->buf) {
            update_latency(self, it);
            GST_LOG_OBJECT(self, "frame out pts=%" GST_TIME_FORMAT " took=%" G_GINT64_FORMAT "us",
                           GST_TIME_ARGS(GST_BUFFER_PTS(it->buf.get())),
                           g_get_monotonic_time() - it->t_in);
            ret = gst_pad_push(self->srcpad, it->buf.release());
        } else {
            gst_pad_push_event(self->srcpad, it->ev.release());
        }
        owned.reset();
        lk.lock();
        p->pushing = FALSE;
        p->cond.notify_all();
        if (ret != GST_FLOW_OK) {
            p->flow_ret = ret;
            p->cond.notify_all();
            if (ret == GST_FLOW_EOS) {
                GST_DEBUG_OBJECT(self, "downstream EOS: dropping frames until EOS event");
                ret = GST_FLOW_OK;
                continue;
            }
            /* upstream sent EOS: no chain call is left to return it */
            lost = p->eos && !p->err_posted && flow_is_fatal(ret);
            break;
        }
    }
    lk.unlock();
    if (ret != GST_FLOW_OK)
        GST_DEBUG_OBJECT(self, "task paused flow=%s", gst_flow_get_name(ret));
    if (lost)
        GST_ELEMENT_FLOW_ERROR(self, ret);
    gst_pad_pause_task(self->srcpad);
}

static gboolean dxinfer_src_activate_mode(GstPad *pad, GstObject *parent, GstPadMode mode,
                                          gboolean active) noexcept
{
    GstDxInfer *self = GST_DXINFER(parent);
    Impl *p = self->impl;
    if (mode != GST_PAD_MODE_PUSH)
        return FALSE;
    {
        std::lock_guard<dxs::Mutex> lk(p->lock);
        p->flushing = !active;
        if (active) {
            p->flow_ret = GST_FLOW_OK;
            p->eos = p->flow_returned = FALSE;
        }
        p->cond.notify_all();
    }
    return active ? gst_pad_start_task(pad, src_loop, self, nullptr) : gst_pad_stop_task(pad);
}

/* On failure *err holds the reason (load error, or load status mapped to GError). */
static gboolean load_backend(GstDxInfer *self, const char *name, GError **err,
                             bool *loaded = nullptr)
{
    Impl *p = self->impl;
    const dxs_module_info_t *mi = dxs_module_load(nullptr, name, err);
    if (loaded)
        *loaded = mi != nullptr;
    if (!mi) {
        if (std::strcmp(name, "dxrt") == 0 && *err && std::strstr((*err)->message, DXS_MODULE_DEP_MISSING)) {
            gchar *why = g_strdup((*err)->message);
            g_clear_error(err);
            g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_INIT,
                        "dxrt: DX-RT v2 is not installed; install " DXRT_INSTALL_HINT
                        " and the NPU driver (%s)",
                        why);
            g_free(why);
        }
        if (std::strcmp(name, "dxrt") != 0 && std::strcmp(name, "vnpu") != 0 &&
            g_error_matches(*err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NOT_FOUND)) {
            GST_DEBUG_OBJECT(self, "backend refused value=%s reason='%s'", name, (*err)->message);
            g_clear_error(err);
            g_set_error(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_SETTINGS,
                        "unknown infer-backend '%s', expected auto, dxrt or vnpu", name);
        }
        return FALSE;
    }
    if (mi->ops_kind != DXS_OPS_INFER || !mi->ops) {
        g_set_error(err, GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_INIT,
                    "dxs-%s has no inference backend", name);
        return FALSE;
    }
    const dxs_infer_ops_t *ops = static_cast<const dxs_infer_ops_t *>(mi->ops);
    char msg[DXS_MSG_LEN] = "";
    const gint64 t0 = g_get_monotonic_time();
    int st = ops->load(self->model_path, self->device_id, on_infer_event, self, GST_OBJECT(self),
                       &p->h, msg);
    if (st != DXS_OK) {
        GST_DEBUG_OBJECT(self, "model load failed backend=%s status=%d reason='%s'", name, st, msg);
        dxs_status_to_gerror(st, msg, err);
        return FALSE;
    }
    p->ops = ops;
    p->mod_name = name;
    GST_INFO_OBJECT(self, "backend loaded name=%s model='%s' device=%d took=%" G_GINT64_FORMAT "ms",
                    name, self->model_path, self->device_id, (g_get_monotonic_time() - t0) / 1000);
    return TRUE;
}

static const char *const *pre_order(const GstDxInfer *self)
{
    if (self->pre_library && *self->pre_library)
        return PRE_CUSTOM;
    if (self->mode == MODE_SECONDARY)
        return PRE_SECONDARY;
    return self->impl->mod_name == "vnpu" ? PRE_PRIMARY_VNPU : PRE_PRIMARY;
}

/* the preprocessor named by the property, nullptr for auto */
static const char *pick_name(const GstDxInfer *self)
{
    const char *n = self->pre_name;
    return n && *n && std::strcmp(n, "auto") != 0 ? n : nullptr;
}

/* A: candidates of the priority table usable with this backend and mode */
static void build_cands(GstDxInfer *self, std::string &skipped, std::string &broken)
{
    Impl *p = self->impl;
    const uint32_t secondary = self->mode == MODE_SECONDARY;
    const char *const *order = pre_order(self);
    const char *want = pick_name(self);
    std::vector<std::string> names;
    for (const char *const *o = order; *o; o++)
        if (!want || std::strcmp(want, *o) == 0)
            names.emplace_back(*o);
    for (const std::string &name : names) {
        const dxs_preprocess_ops_t *ops = nullptr;
        if (name == "libyuv") {
            ops = &dxs_pre_libyuv;
        } else if (name == "custom") {
            ops = &dxs_pre_custom;
        } else {
            GError *e = nullptr;
            const dxs_module_info_t *mi = dxs_module_load(nullptr, name.c_str(), &e);
            if (!mi) {
                GST_DEBUG_OBJECT(self, "preprocessor unavailable name=%s reason='%s'", name.c_str(),
                                 e->message);
                g_error_free(e);
                note(skipped, name, "no module");
                continue;
            }
            ops = static_cast<const dxs_preprocess_ops_t *>(mi->pre);
            if (!ops) {
                note(skipped, name, "module has no preprocessor");
                continue;
            }
        }
        char msg[DXS_MSG_LEN] = "";
        int rc;
        if (ops->available && (rc = ops->available(secondary, msg)) != DXS_OK) {
            note(skipped, name, msg);
            if (rc != DXS_ERR_NOT_FOUND && rc != DXS_ERR_FORMAT)
                note(broken, name, msg);
            continue;
        }
        uint32_t kinds = ops->dst_kinds & p->info->in_kinds;
        /* a VNPU slot is private to the backend of the same module */
        if (name != p->mod_name)
            kinds &= ~DXS_IN_BIT(DXS_IN_VNPU);
        if (!kinds) {
            note(skipped, name, "writes no input kind the backend takes");
            continue;
        }
        p->cands.push_back(cand_t{ ops, name, kinds });
    }
}

static void unload(GstDxInfer *self)
{
    Impl *p = self->impl;
    {
        std::lock_guard<dxs::Mutex> hl(p->h_lock);
        p->ready = false;
    }
    p->pp.reset();
    p->views.clear();
    p->cands.clear();
    if (p->h)
        p->ops->unload(p->h);
    p->h = nullptr;
    p->ops = nullptr;
    p->info = nullptr;
}

/* "v" (every channel) or "v1,v2,v3", finite; positive: every value > 0 */
static bool parse_channels(const char *s, bool positive, float v[3])
{
    gchar **t = g_strsplit(s, ",", -1);
    const guint n = g_strv_length(t);
    bool ok = n == 1 || n == 3;
    for (guint i = 0; ok && i < n; i++) {
        gchar *end = nullptr;
        const double d = g_ascii_strtod(g_strstrip(t[i]), &end);
        ok = end != t[i] && !*end && std::isfinite(d) && (!positive || d > 0);
        v[i] = static_cast<float>(d);
    }
    g_strfreev(t);
    if (ok && n == 1)
        v[1] = v[2] = v[0];
    return ok;
}

static gboolean dxinfer_start(GstDxInfer *self)
{
    Impl *p = self->impl;
    if (!self->model_path) {
        post_status(self, DXS_ERR_NOT_FOUND, "Property 'model-path' is not set");
        return FALSE;
    }
    if (self->bad_roi) {
        std::string m = std::string("Invalid roi '") + self->bad_roi +
                        "', expected x1,y1,x2,y2 with x2>x1, y2>y1 (or -1,-1,-1,-1)";
        post_status(self, DXS_ERR_INVALID, m.c_str());
        return FALSE;
    }
    float mean[3] = { 0, 0, 0 }, stdev[3] = { 255, 255, 255 };
    const bool has_mean = self->input_mean && *self->input_mean;
    const bool has_std = self->input_std && *self->input_std;
    if ((has_mean && !parse_channels(self->input_mean, false, mean)) ||
        (has_std && !parse_channels(self->input_std, true, stdev))) {
        post_status(self, DXS_ERR_INVALID,
                    "Invalid input-mean / input-std, expected v or v1,v2,v3 (std > 0)");
        return FALSE;
    }
    GError *err = nullptr;
    if (self->backend && std::strcmp(self->backend, "auto") != 0) {
        load_backend(self, self->backend, &err);
    } else if (bool dxrt_loaded; !load_backend(self, "dxrt", &err, &dxrt_loaded)) {
        GError *first = err;
        err = nullptr;
        if (!load_backend(self, "vnpu", &err)) {
            /* vnpu not installed (no module, or libdxvnpu missing): the dxrt error is the cause */
            if (dxrt_loaded &&
                (g_error_matches(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NOT_FOUND) ||
                 std::strstr(err->message, DXS_MODULE_DEP_MISSING))) {
                err->domain = first->domain;
                err->code = first->code;
            }
            g_prefix_error(&err, "%s; ", first->message);
        } else if (dxrt_loaded)
            GST_ELEMENT_WARNING(self, RESOURCE, OPEN_READ, ("The dxrt backend failed; using vnpu"),
                                ("backend fallback from=dxrt to=vnpu reason='%s'",
                                 first->message));
        else
            GST_INFO_OBJECT(self, "backend fallback: dxrt unavailable to=vnpu reason='%s'",
                            first->message);
        g_error_free(first);
    }
    if (err) {
        DXS_ELEMENT_POST(self, GST_MESSAGE_ERROR, err->domain, err->code,
                         g_strdup_printf("Cannot load the inference backend: %s", err->message),
                         g_strdup_printf("backend load failed backend=%s model='%s' device=%d",
                                         self->backend ? self->backend : "auto",
                                         self->model_path, self->device_id));
        g_error_free(err);
        return FALSE;
    }
    p->seq = 0;
    p->info = p->ops->info(p->h);
    const bool custom = self->pre_library && *self->pre_library;
    const dxs_tensor_desc_t *d = p->info && p->info->num_inputs ? &p->info->inputs[0] : nullptr;
    dxs_image_input_t im{};
    const bool image = d && dxs_image_input(d, &im);
    if (!d || (!custom && !image)) {
        post_status(self, DXS_ERR_FORMAT,
                    ("Model input must be NHWC or NCHW, uint8 or float32, 1 or 3 channels; "
                     "the model has " + desc_str(d)).c_str());
        unload(self);
        return FALSE;
    }
    if ((has_mean || has_std) && (custom || d->dtype != DXS_DTYPE_F32)) {
        post_status(self, DXS_ERR_INVALID,
                    "The input-mean / input-std properties apply to float32 model inputs of the "
                    "built-in preprocessors only");
        unload(self);
        return FALSE;
    }
    dxs_pre_cfg_t &c = p->cfg;
    c = dxs_pre_cfg_t{};
    if (image) {
        c.width = im.w;
        c.height = im.h;
        c.row_stride = im.sy;
    } else if (d->rank == 4) {
        c.width = d->dims[2];
        c.height = d->dims[1];
        c.row_stride = d->strides[1];
    }
    std::memcpy(c.mean, mean, sizeof mean);
    std::memcpy(c.std, stdev, sizeof stdev);
    c.size = d->storage;
    c.color = self->color == COLOR_BGR ? DXS_COLOR_BGR : DXS_COLOR_RGB;
    c.keep_ratio = self->keep_ratio;
    c.pad_value = self->pad_value;
    c.secondary = self->mode == MODE_SECONDARY;
    c.device = self->device_id;
    c.log = GST_OBJECT(self);
    c.min_w = self->min_w;
    c.min_h = self->min_h;
    if (self->mode == MODE_PRIMARY && self->roi[0] != -1)
        c.crop = dxs_recti_t{ self->roi[0], self->roi[1], self->roi[2] - self->roi[0],
                              self->roi[3] - self->roi[1] };
    c.model = p->info;
    c.library = custom ? self->pre_library : nullptr;
    c.config = self->pre_config;
    char msg[DXS_MSG_LEN] = "";
    int st = custom ? dxs_pre_custom_check(&c, msg) : DXS_OK;
    if (st != DXS_OK) {
        post_status(self, st, why("Cannot use the custom preprocessor", msg).c_str());
        unload(self);
        return FALSE;
    }
    if (const char *want = pick_name(self)) {
        std::string list;
        bool known = false;
        for (const char *const *o = pre_order(self); *o; o++) {
            known = known || std::strcmp(want, *o) == 0;
            list += std::string(list.empty() ? "" : ", ") + *o;
        }
        if (!known) {
            const std::string m =
                std::string("Preprocessor '") + want + "' is not one of auto, " + list +
                (custom ? " (preprocess-library-file-path is set)"
                        : self->mode == MODE_SECONDARY ? " (mode=secondary)" : "");
            post_status(self, DXS_ERR_INVALID, m.c_str());
            unload(self);
            return FALSE;
        }
    }
    std::string skipped, broken;
    build_cands(self, skipped, broken);
    if (p->cands.empty()) {
        post_status(self, DXS_ERR_FORMAT,
                    ("No usable preprocessor: " + skipped).c_str());
        unload(self);
        return FALSE;
    }
    if (!broken.empty())
        GST_ELEMENT_WARNING(self, RESOURCE, OPEN_READ,
                            ("Preprocessor unavailable, the next one is used: %s",
                             broken.c_str()),
                            ("preprocessor unavailable '%s' using='%s'", broken.c_str(),
                             p->cands.front().name.c_str()));
    std::string names;
    for (const cand_t &k : p->cands) {
        names += names.empty() ? "" : ", ";
        names += k.name + " (";
        for (uint32_t kind : KIND_ORDER)
            if (k.kinds & DXS_IN_BIT(kind))
                names += std::string(names.back() == '(' ? "" : "/") + kind_name(kind);
        names += ")";
    }
    GST_INFO_OBJECT(self, "preprocessors ordered list='%s' skipped='%s'", names.c_str(),
                    skipped.c_str());
    if ((self->library && *self->library) || (self->pp_params && *self->pp_params)) {
        pp_model_t m;
        pp_model_info(p->info, m);
        std::string params, perr;
        int st = DXS_ERR_INVALID;
        if (dxs::params_to_json(self->pp_params, params, perr))
            p->pp = dxs::Postproc::open(self->library ? self->library : "", params, m.info,
                                        perr, &st);
        if (!p->pp) {
            post_status(self, st, why("Cannot set up postprocessing", perr.c_str()).c_str());
            unload(self);
            return FALSE;
        }
        p->in_w = m.info.in_w;
        p->in_h = m.info.in_h;
    }
    std::lock_guard<dxs::Mutex> hl(p->h_lock);
    p->ready = true;
    p->vnpu_off = false;
    return TRUE;
}

static void reset_run(GstDxInfer *self)
{
    Impl *p = self->impl;
    p->stats.reset();
    p->pp_warned = 0;
    p->latency = 0;
    std::lock_guard<dxs::Mutex> lk(p->lock);
    p->err_st = DXS_OK;
    p->err_msg.clear();
    p->err_posted = FALSE;
    p->err_done = FALSE;
    p->failures = 0;
    p->queue_limit = 8;
}

/* PAUSED->READY: streaming stopped */
static void stop_streams(GstDxInfer *self)
{
    Impl *p = self->impl;
    if (!p->h)
        return;
    {
        std::unique_lock<dxs::Mutex> lk(p->lock);
        drop_queue(self, FALSE);
        p->limbo.clear();
        drain(self, lk);
        p->by_seq.clear();
        p->finished.clear();
    }
    for (auto &e : p->streams) {
        stream_t &st = e.second;
        if (!st.pre)
            continue;
        st.cand->ops->destroy(st.pre);
        if (st.cpu)
            dxs_pre_libyuv.destroy(st.cpu);
        p->ops->close_path(st.path);
    }
    p->streams.clear();
    std::lock_guard<dxs::Mutex> lk(p->lock);
    p->paths.clear();
}

static GstStateChangeReturn dxinfer_change_state(GstElement *e, GstStateChange t) noexcept
{
    GstDxInfer *self = GST_DXINFER(e);
    if (t == GST_STATE_CHANGE_NULL_TO_READY && !dxinfer_start(self))
        return GST_STATE_CHANGE_FAILURE;
    if (t == GST_STATE_CHANGE_READY_TO_PAUSED)
        reset_run(self);
    GstStateChangeReturn ret = GST_ELEMENT_CLASS(gst_dxinfer_parent_class)->change_state(e, t);
    if (t == GST_STATE_CHANGE_PAUSED_TO_READY ||
        (t == GST_STATE_CHANGE_READY_TO_PAUSED && ret == GST_STATE_CHANGE_FAILURE))
        stop_streams(self);
    if (t == GST_STATE_CHANGE_PAUSED_TO_READY)
        self->impl->stats.log(GST_CAT_DEFAULT, G_OBJECT(self), "dxinfer-stats");
    if (t == GST_STATE_CHANGE_READY_TO_NULL ||
        (t == GST_STATE_CHANGE_NULL_TO_READY && ret == GST_STATE_CHANGE_FAILURE))
        unload(self);
    return ret;
}

static void dxinfer_set_property(GObject *obj, guint id, const GValue *v, GParamSpec *ps) noexcept
{
    GstDxInfer *self = GST_DXINFER(obj);
    switch (id) {
    case PROP_MODEL_PATH:
        g_free(self->model_path);
        self->model_path = g_value_dup_string(v);
        break;
    case PROP_MODE: self->mode = static_cast<DxInferMode>(g_value_get_enum(v)); break;
    case PROP_BACKEND:
        g_free(self->backend);
        self->backend = g_value_dup_string(v);
        break;
    case PROP_INFERENCE_ID: self->inference_id = g_value_get_uint(v); break;
    case PROP_KEEP_RATIO: self->keep_ratio = g_value_get_boolean(v); break;
    case PROP_PAD_VALUE: self->pad_value = g_value_get_uint(v); break;
    case PROP_COLOR_FORMAT: self->color = static_cast<DxInferColor>(g_value_get_enum(v)); break;
    case PROP_ROI: {
        gint r[4];
        const gchar *s = g_value_get_string(v);
        if (s && std::sscanf(s, "%d,%d,%d,%d", &r[0], &r[1], &r[2], &r[3]) == 4 &&
            ((r[0] == -1 && r[1] == -1 && r[2] == -1 && r[3] == -1) ||
             (r[0] >= 0 && r[1] >= 0 && r[2] > r[0] && r[3] > r[1]))) {
            std::memcpy(self->roi, r, sizeof r);
            g_clear_pointer(&self->bad_roi, g_free);
        } else {
            g_free(self->bad_roi);
            self->bad_roi = g_strdup(s ? s : "");
        }
        break;
    }
    case PROP_TARGET_CLASS_ID: self->target_class = g_value_get_int(v); break;
    case PROP_TARGET_INFERENCE_ID: self->target_infer_id = g_value_get_int(v); break;
    case PROP_MIN_W: self->min_w = g_value_get_uint(v); break;
    case PROP_MIN_H: self->min_h = g_value_get_uint(v); break;
    case PROP_INTERVAL: self->interval = g_value_get_uint(v); break;
    case PROP_ATTACH_TENSORS: self->attach = g_value_get_boolean(v); break;
    case PROP_MAX_FAILURES: self->max_failures = g_value_get_uint(v); break;
    case PROP_LIBRARY:
        g_free(self->library);
        self->library = g_value_dup_string(v);
        break;
    case PROP_PP_PARAMS:
        g_free(self->pp_params);
        self->pp_params = g_value_dup_string(v);
        break;
    case PROP_PRE_LIBRARY:
        g_free(self->pre_library);
        self->pre_library = g_value_dup_string(v);
        break;
    case PROP_PRE_CONFIG:
        g_free(self->pre_config);
        self->pre_config = g_value_dup_string(v);
        break;
    case PROP_PREPROCESSOR:
        g_free(self->pre_name);
        self->pre_name = g_value_dup_string(v);
        break;
    case PROP_DEVICE_ID: self->device_id = g_value_get_int(v); break;
    case PROP_INPUT_MEAN:
        g_free(self->input_mean);
        self->input_mean = g_value_dup_string(v);
        break;
    case PROP_INPUT_STD:
        g_free(self->input_std);
        self->input_std = g_value_dup_string(v);
        break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps); return;
    }
    if (gst_debug_category_get_threshold(GST_CAT_DEFAULT) >= GST_LEVEL_DEBUG) {
        gchar *val = gst_value_serialize(v);
        GST_DEBUG_OBJECT(self, "property set %s=%s", ps->name, val ? val : "");
        g_free(val);
    }
}

static void dxinfer_get_property(GObject *obj, guint id, GValue *v, GParamSpec *ps) noexcept
{
    GstDxInfer *self = GST_DXINFER(obj);
    switch (id) {
    case PROP_MODEL_PATH: g_value_set_string(v, self->model_path); break;
    case PROP_MODE: g_value_set_enum(v, self->mode); break;
    case PROP_BACKEND: g_value_set_string(v, self->backend); break;
    case PROP_INFERENCE_ID: g_value_set_uint(v, self->inference_id); break;
    case PROP_KEEP_RATIO: g_value_set_boolean(v, self->keep_ratio); break;
    case PROP_PAD_VALUE: g_value_set_uint(v, self->pad_value); break;
    case PROP_COLOR_FORMAT: g_value_set_enum(v, self->color); break;
    case PROP_ROI:
        g_value_take_string(v, g_strdup_printf("%d,%d,%d,%d", self->roi[0], self->roi[1],
                                               self->roi[2], self->roi[3]));
        break;
    case PROP_TARGET_CLASS_ID: g_value_set_int(v, self->target_class); break;
    case PROP_TARGET_INFERENCE_ID: g_value_set_int(v, self->target_infer_id); break;
    case PROP_MIN_W: g_value_set_uint(v, self->min_w); break;
    case PROP_MIN_H: g_value_set_uint(v, self->min_h); break;
    case PROP_INTERVAL: g_value_set_uint(v, self->interval); break;
    case PROP_ATTACH_TENSORS: g_value_set_boolean(v, self->attach); break;
    case PROP_MAX_FAILURES: g_value_set_uint(v, self->max_failures); break;
    case PROP_LIBRARY: g_value_set_string(v, self->library); break;
    case PROP_PP_PARAMS: g_value_set_string(v, self->pp_params); break;
    case PROP_PP_ERRORS: g_value_set_uint64(v, self->impl->stats.get(S_PP)); break;
    case PROP_PRE_LIBRARY: g_value_set_string(v, self->pre_library); break;
    case PROP_PRE_CONFIG: g_value_set_string(v, self->pre_config); break;
    case PROP_PRE_ERRORS: g_value_set_uint64(v, self->impl->stats.get(S_PRE)); break;
    case PROP_STATS: g_value_take_boxed(v, self->impl->stats.snapshot("dxinfer-stats")); break;
    case PROP_PREPROCESSOR: g_value_set_string(v, self->pre_name); break;
    case PROP_DEVICE_ID: g_value_set_int(v, self->device_id); break;
    case PROP_INPUT_MEAN: g_value_set_string(v, self->input_mean); break;
    case PROP_INPUT_STD: g_value_set_string(v, self->input_std); break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
    }
}

static void dxinfer_finalize(GObject *obj) noexcept
{
    GstDxInfer *self = GST_DXINFER(obj);
    g_free(self->model_path);
    g_free(self->backend);
    g_free(self->library);
    g_free(self->pp_params);
    g_free(self->pre_library);
    g_free(self->pre_config);
    g_free(self->pre_name);
    g_free(self->input_mean);
    g_free(self->input_std);
    g_free(self->bad_roi);
    delete self->impl;
    G_OBJECT_CLASS(gst_dxinfer_parent_class)->finalize(obj);
}

static void gst_dxinfer_init(GstDxInfer *self)
{
    self->sinkpad = gst_pad_new_from_static_template(&sink_template, "sink");
    gst_pad_set_chain_function(self->sinkpad, dxinfer_chain);
    gst_pad_set_event_function(self->sinkpad, dxinfer_sink_event);
    gst_pad_set_query_function(self->sinkpad, dxinfer_sink_query);
    GST_PAD_SET_PROXY_CAPS(self->sinkpad);
    GST_PAD_SET_PROXY_ALLOCATION(self->sinkpad);
    gst_element_add_pad(GST_ELEMENT(self), self->sinkpad);
    self->srcpad = gst_pad_new_from_static_template(&src_template, "src");
    gst_pad_set_activatemode_function(self->srcpad, dxinfer_src_activate_mode);
    gst_pad_set_query_function(self->srcpad, dxinfer_src_query);
    GST_PAD_SET_PROXY_CAPS(self->srcpad);
    gst_element_add_pad(GST_ELEMENT(self), self->srcpad);

    self->backend = g_strdup("auto");
    self->pre_name = g_strdup("auto");
    self->keep_ratio = TRUE;
    self->max_failures = 10;
    self->target_class = -1;
    self->target_infer_id = -1;
    self->device_id = -1;
    for (int i = 0; i < 4; i++)
        self->roi[i] = -1;
    self->impl = new Impl();
}

/* the model and preprocessors are set up at NULL->READY */
#define PFLAGS static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)

static void gst_dxinfer_class_init(GstDxInferClass *klass)
{
    GObjectClass *oc = G_OBJECT_CLASS(klass);
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GST_DEBUG_CATEGORY_INIT(dxinfer_debug, "dxinfer", 0, "DX-Stream NPU inference");
    oc->set_property = dxinfer_set_property;
    oc->get_property = dxinfer_get_property;
    oc->finalize = dxinfer_finalize;
    ec->change_state = dxinfer_change_state;

    g_object_class_install_property(oc, PROP_MODEL_PATH,
        g_param_spec_string("model-path", "Model path", "Path to the .dxnn model", nullptr,
                            PFLAGS));
    g_object_class_install_property(oc, PROP_MODE,
        g_param_spec_enum("mode", "Mode", "Inference target", mode_get_type(), MODE_PRIMARY,
                          PFLAGS));
    g_object_class_install_property(oc, PROP_BACKEND,
        g_param_spec_string("infer-backend", "Inference backend",
                            "auto (dxrt, then vnpu), or module name (dxs-<name>.so): dxrt, vnpu",
                            "auto", PFLAGS));
    g_object_class_install_property(oc, PROP_DEVICE_ID,
        g_param_spec_int("device-id", "Device ID",
                         "Inference device index, -1: every device. Not present: error. vnpu: "
                         "the decoder and preprocessor use the same device",
                         -1, 127, -1, PFLAGS));
    g_object_class_install_property(oc, PROP_INFERENCE_ID,
        g_param_spec_uint("inference-id", "Inference ID", "Key for attached tensors",
                          0, G_MAXINT32, 0, PFLAGS));
    g_object_class_install_property(oc, PROP_KEEP_RATIO,
        g_param_spec_boolean("keep-ratio", "Keep ratio", "Letterbox to keep aspect ratio", TRUE,
                             PFLAGS));
    g_object_class_install_property(oc, PROP_PAD_VALUE,
        g_param_spec_uint("pad-value", "Pad value", "Letterbox fill value", 0, 255, 0, PFLAGS));
    g_object_class_install_property(oc, PROP_COLOR_FORMAT,
        g_param_spec_enum("color-format", "Color format", "Model input channel order",
                          color_get_type(), COLOR_RGB, PFLAGS));
    g_object_class_install_property(oc, PROP_INPUT_MEAN,
        g_param_spec_string("input-mean", "Input mean",
                            "Float32 model input: (pixel - mean) / std, in pixel units (0-255), "
                            "v or v1,v2,v3 in model channel order; gray uses the first. "
                            "Unset: 0",
                            nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_INPUT_STD,
        g_param_spec_string("input-std", "Input std",
                            "Float32 model input divisor, see input-mean. Unset: 255 (pixel / "
                            "255)",
                            nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_PREPROCESSOR,
        g_param_spec_string("preprocessor", "Preprocessor",
                            "auto (vnpu backend: vnpu, rga, gles, libyuv; else rga, gles, libyuv, "
                            "vnpu; secondary: rga, gles, libyuv), or one "
                            "of them: only that one is used, ERROR if it cannot take the stream",
                            "auto", PFLAGS));
    g_object_class_install_property(oc, PROP_PRE_LIBRARY,
        g_param_spec_string("preprocess-library-file-path", "Preprocess library",
                            "User preprocess .so built against dxs_preproc.h; replaces "
                            "the built-in preprocessors",
                            nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_PRE_CONFIG,
        g_param_spec_string("preprocess-config", "Preprocess config",
                            "JSON passed to the preprocess library", nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_STATS, dxs::stats_param_spec());
    g_object_class_install_property(oc, PROP_PRE_ERRORS,
        g_param_spec_uint64("preprocess-errors", "Preprocess errors",
                            "Targets passed without results because preprocessing refused them",
                            0, G_MAXUINT64, 0,
                            static_cast<GParamFlags>(G_PARAM_READABLE | G_PARAM_STATIC_STRINGS)));
    g_object_class_install_property(oc, PROP_ROI,
        g_param_spec_string("roi", "ROI", "x1,y1,x2,y2 (-1: whole frame)", "-1,-1,-1,-1", PFLAGS));
    g_object_class_install_property(oc, PROP_TARGET_CLASS_ID,
        g_param_spec_int("target-class-id", "Target class",
                         "Secondary: object label (-1: all), combined with target-inference-id",
                         -1, G_MAXINT, -1, PFLAGS));
    g_object_class_install_property(oc, PROP_TARGET_INFERENCE_ID,
        g_param_spec_int("target-inference-id", "Target inference id",
                         "Secondary: only objects created by the dxinfer with this inference-id "
                         "(-1: any)", -1, G_MAXINT, -1, PFLAGS));
    g_object_class_install_property(oc, PROP_MIN_W,
        g_param_spec_uint("min-object-width", "Min width", "Secondary: minimum box width",
                          0, G_MAXUINT, 0, PFLAGS));
    g_object_class_install_property(oc, PROP_MIN_H,
        g_param_spec_uint("min-object-height", "Min height", "Secondary: minimum box height",
                          0, G_MAXUINT, 0, PFLAGS));
    g_object_class_install_property(oc, PROP_INTERVAL,
        g_param_spec_uint("interval", "Interval", "Frames skipped between inferences",
                          0, G_MAXUINT, 0, PFLAGS));
    g_object_class_install_property(oc, PROP_ATTACH_TENSORS,
        g_param_spec_boolean("attach-tensors", "Attach tensors", "Copy output tensors into meta",
                             FALSE, PFLAGS));
    g_object_class_install_property(oc, PROP_MAX_FAILURES,
        g_param_spec_uint("max-consecutive-failures", "Max consecutive failures",
                          "Inference requests (any stream) that may fail in a row before an "
                          "error stops the pipeline; fewer post a warning and the frame passes "
                          "without results", 1, G_MAXUINT, 10, PFLAGS));
    g_object_class_install_property(oc, PROP_LIBRARY,
        g_param_spec_string("library-file-path", "Postprocess library",
                            "Postprocess .so: a file name is looked up in the dxpp dir "
                            "(DXPP_MODULE_PATH), a path is used as is", nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_PP_PARAMS,
        g_param_spec_string("postprocess-params", "Postprocess params",
                            "Params for the .so as key=value pairs, e.g. \"score_threshold=0.4,"
                            "nms_threshold=0.5\"; lists as <\"a\",\"b\">",
                            nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_PP_ERRORS,
        g_param_spec_uint64("postprocess-errors", "Postprocess errors",
                            "Frames passed without results because postprocess failed",
                            0, G_MAXUINT64, 0,
                            static_cast<GParamFlags>(G_PARAM_READABLE | G_PARAM_STATIC_STRINGS)));

    gst_element_class_add_static_pad_template(ec, &sink_template);
    gst_element_class_add_static_pad_template(ec, &src_template);
    gst_element_class_set_static_metadata(ec, "DXInfer", "Filter/Video",
                                          "Runs a model on the DEEPX NPU", "DEEPX");
}
