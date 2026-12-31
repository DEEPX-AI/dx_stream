#include "gstdxvnpudec.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <gst/video/video.h>
#include "dxs_sync.h"
#include "dxs_vnpu_memory.h"
#include "dxvnpu_common.h"
#include "dxvnpu_memory.h"

GST_DEBUG_CATEGORY_STATIC(dxvnpudec_debug);
#define GST_CAT_DEFAULT dxvnpudec_debug

enum { PROP_0, PROP_DEVICE_ID };

#define SINK_CAPS                                                            \
    "video/x-h264, stream-format=(string)byte-stream, alignment=(string)au; " \
    "video/x-h265, stream-format=(string)byte-stream, alignment=(string)au"
#define SRC_CAPS                                                        \
    GST_VIDEO_CAPS_MAKE_WITH_FEATURES(DXS_VNPU_CAPS_FEATURE, "NV12") "; " \
    GST_VIDEO_CAPS_MAKE("NV12")

/* pending frames this far behind the newest output were dropped by the device */
constexpr guint32 kReorderWindow = 32;
/* frames the device holds between put and get, for the latency report */
constexpr guint kDeviceDepth = 4;
constexpr gint kMaxDevices = 16;

/* decoders per device in the process, an automatic one goes to the least used */
static std::atomic<gint> g_decoders[kMaxDevices];

namespace {
struct Impl {
    gint device_id = -1; /* object lock */

    /* stream lock */
    dxvnpu_pipeline_t pl = nullptr;
    dxvnpu_codec_t codec = DXVNPU_CODEC_UNKNOWN;
    gint width = 0, height = 0;
    GstVideoCodecState *in_state = nullptr;
    bool device_out = false; /* downstream takes memory:DXVnpu frames */
    guint relays = 1;        /* device frame relays reserved for the dxinfers downstream */
    bool pl_device = false;  /* mode the current device pipeline was created with */
    gint32 pl_dev_id = -1;
    gint want_dev = -1;      /* device the dxinfers downstream need, -1 any */
    DxvnPipelineOwner *owner = nullptr; /* device mode: shared with the frames */
    bool task = false;
    bool eos_sent = false;
    guint64 lost = 0; /* frames put to the device that never came out */
    bool need_key = false; /* a drain remade the pipeline: it decodes from the next keyframe */

    std::atomic<bool> flushing{false}; /* FLUSH_START .. flush(), or going to READY */
    std::atomic<bool> stop{false};     /* asks the output task to exit */
    std::atomic<bool> pushing{false};  /* the output task is in push_output */
    std::atomic<bool> to_host{false};  /* downstream refused device frames: handle_frame switches */
    GstVideoCodecFrame *keep = nullptr; /* stream lock: the frame in handle_frame during a switch */

    dxs::Mutex lock; /* output task result */
    dxs::Cond cond;
    GstFlowReturn flow = GST_FLOW_OK;
    bool posted = false;   /* the task posted the ERROR behind flow */
    bool returned = false; /* flow went upstream from handle_frame */
    bool hw_eos = false;
    guint64 progress = 0;
};
} // namespace

struct _GstDxVnpuDec {
    GstVideoDecoder parent;
    Impl *impl;
};

G_DEFINE_TYPE(GstDxVnpuDec, gst_dxvnpudec, GST_TYPE_VIDEO_DECODER)

static void wake(Impl *p) noexcept
{
    std::lock_guard<dxs::Mutex> lk(p->lock);
    p->cond.notify_all();
}

/* upstream learns of these only from a chain return, never after EOS */
static bool flow_is_fatal(GstFlowReturn f) noexcept
{
    return f == GST_FLOW_NOT_LINKED || f < GST_FLOW_EOS;
}

/* the output task has stopped (flush, error, not-linked): feeding the device would block */
static bool halted(Impl *p) noexcept
{
    if (p->flushing)
        return true;
    std::lock_guard<dxs::Mutex> lk(p->lock);
    return p->flow != GST_FLOW_OK;
}

static void stop_task(GstDxVnpuDec *self, bool stream_locked) noexcept
{
    Impl *p = self->impl;
    if (!p->task)
        return;
    p->stop = true;
    wake(p);
    /* the task takes the stream lock to finish frames */
    if (stream_locked)
        GST_VIDEO_DECODER_STREAM_UNLOCK(self);
    gst_pad_stop_task(GST_VIDEO_DECODER_SRC_PAD(self));
    if (stream_locked)
        GST_VIDEO_DECODER_STREAM_LOCK(self);
    p->task = false;
    GST_DEBUG_OBJECT(self, "output task stopped");
}

static void destroy_pipeline(GstDxVnpuDec *self, bool stream_locked) noexcept
{
    Impl *p = self->impl;
    stop_task(self, stream_locked);
    if (p->owner) {
        /* frames still queued downstream need their pipeline for a relay */
        dxvn_owner_unref(p->owner);
        p->owner = nullptr;
        p->pl = nullptr;
        GST_DEBUG_OBJECT(self, "device pipeline released");
    } else if (p->pl) {
        dxvnpu_pipeline_destroy(&p->pl);
        GST_DEBUG_OBJECT(self, "device pipeline destroyed");
    }
    if (p->pl_dev_id >= 0 && p->pl_dev_id < kMaxDevices)
        g_decoders[p->pl_dev_id]--;
    p->pl_dev_id = -1;
    p->eos_sent = false;
    std::lock_guard<dxs::Mutex> lk(p->lock);
    p->flow = GST_FLOW_OK;
    p->posted = p->returned = false;
    p->hw_eos = false;
}

static void release_pending(GstVideoDecoder *dec) noexcept
{
    GstVideoCodecFrame *keep = GST_DXVNPUDEC(dec)->impl->keep;
    GList *frames = gst_video_decoder_get_frames(dec);
    for (GList *l = frames; l; l = l->next)
        if (l->data != keep)
            gst_video_decoder_release_frame(
                dec, gst_video_codec_frame_ref(static_cast<GstVideoCodecFrame *>(l->data)));
    g_list_free_full(frames, reinterpret_cast<GDestroyNotify>(gst_video_codec_frame_unref));
}

/* stream lock held. put_buffer took these frames but no output came (broken stream, or the
 * runtime lost them: PCIE_SEND_BUF_ACQUIRE_FAIL when outputs wait >~3 s). A resubmit would break
 * the reference chain and one frame is not worth an ERROR, so they are dropped with a WARNING */
static void drop_stale(GstVideoDecoder *dec, guint32 newest) noexcept
{
    Impl *p = GST_DXVNPUDEC(dec)->impl;
    GList *frames = gst_video_decoder_get_frames(dec);
    for (GList *l = frames; l; l = l->next) {
        auto *f = static_cast<GstVideoCodecFrame *>(l->data);
        if (newest - f->system_frame_number > kReorderWindow &&
            newest - f->system_frame_number < G_MAXUINT32 / 2) {
            GST_WARNING_OBJECT(dec, "frame dropped frame=%u lost=%" G_GUINT64_FORMAT
                               " reason='never came out of the device'",
                               f->system_frame_number, ++p->lost);
            /* newer frames are out already: as a normal drop its older PTS would switch the
             * base class to reordered output, which then re-stamps every later frame */
            GST_VIDEO_CODEC_FRAME_SET_DECODE_ONLY(f);
            gst_video_decoder_drop_frame(dec, gst_video_codec_frame_ref(f));
        }
    }
    g_list_free_full(frames, reinterpret_cast<GDestroyNotify>(gst_video_codec_frame_unref));
}

/* stream lock held */
static GstVideoCodecState *set_output(GstDxVnpuDec *self, guint w, guint h) noexcept
{
    Impl *p = self->impl;
    GstVideoCodecState *st = gst_video_decoder_set_output_state(
        GST_VIDEO_DECODER(self), GST_VIDEO_FORMAT_NV12, w, h, p->in_state);
    if (p->device_out) {
        st->caps = gst_video_info_to_caps(&st->info);
        gst_caps_set_features(st->caps, 0, gst_caps_features_new(DXS_VNPU_CAPS_FEATURE, nullptr));
    }
    return st;
}

/* zero-copy path: the device frame handle moves into the output buffer */
static GstFlowReturn push_device(GstDxVnpuDec *self, dxvn::Buffer &b, GstVideoCodecFrame *frame,
                                 const dxvnpu_frame_info_t &fi) noexcept
{
    GstVideoDecoder *dec = GST_VIDEO_DECODER(self);
    Impl *p = self->impl;
    GstVideoCodecState *st = gst_video_decoder_get_output_state(dec);
    if (!st || GST_VIDEO_INFO_WIDTH(&st->info) != static_cast<gint>(fi.width) ||
        GST_VIDEO_INFO_HEIGHT(&st->info) != static_cast<gint>(fi.height)) {
        GST_INFO_OBJECT(self, "output renegotiated size=%ux%u", fi.width, fi.height);
        if (st)
            gst_video_codec_state_unref(st);
        st = set_output(self, fi.width, fi.height);
    }
    gst_video_codec_state_unref(st);
    /* N relays need N - 1 extra references, taken before the first one */
    guint n = 1;
    while (n < p->relays && dxvnpu_buffer_ref(b.get()) == DXVNPU_OK)
        n++;
    frame->output_buffer = gst_buffer_new();
    gst_buffer_append_memory(frame->output_buffer,
                             dxvn_memory_wrap(b.take(), fi, p->pl_dev_id, p->owner, n));
    drop_stale(dec, frame->system_frame_number);
    GstFlowReturn ret = gst_video_decoder_finish_frame(dec, frame);
    if (ret != GST_FLOW_OK)
        GST_DEBUG_OBJECT(self, "finish frame flow=%s", gst_flow_get_name(ret));
    return ret;
}

/* stream lock held; copies one decoded frame out of the device buffer. posted: an ERROR
 * was posted for the returned flow */
static GstFlowReturn push_output(GstDxVnpuDec *self, dxvn::Buffer &b, bool &posted) noexcept
{
    GstVideoDecoder *dec = GST_VIDEO_DECODER(self);
    Impl *p = self->impl;
    dxvnpu_buffer_type_t type = DXVNPU_BUFFER_BITSTREAM;
    dxvnpu_frame_info_t fi{};
    uint64_t pts = 0;
    const void *data = nullptr;
    size_t size = 0;
    dxvnpu_status_t s;
    if ((s = dxvnpu_buffer_get_type(b.get(), &type))) {
        DXVN_ERROR(self, "Cannot read the decoded frame", "dxvnpu_buffer_get_type", s);
        posted = true;
        return GST_FLOW_ERROR;
    }
    if (type != DXVNPU_BUFFER_FRAME) {
        GST_WARNING_OBJECT(self, "output buffer ignored type=%d reason='not a frame'", type);
        return GST_FLOW_OK;
    }
    if ((s = dxvnpu_buffer_get_frame_info(b.get(), &fi))) {
        DXVN_ERROR(self, "Cannot read the decoded frame", "dxvnpu_buffer_get_frame_info", s);
        posted = true;
        return GST_FLOW_ERROR;
    }
    if ((s = dxvnpu_buffer_get_pts(b.get(), &pts))) {
        DXVN_ERROR(self, "Cannot read the decoded frame", "dxvnpu_buffer_get_pts", s);
        posted = true;
        return GST_FLOW_ERROR;
    }
    if (p->pl_device) {
        if (fi.format != DXVNPU_COLOR_YUV420SP || fi.width == 0 || fi.height == 0 ||
            fi.stride < fi.width || fi.slice_height < fi.height || fi.width > G_MAXINT ||
            fi.height > G_MAXINT) {
            GST_ELEMENT_ERROR(self, STREAM, DECODE, ("DEEPX vnpu returned an invalid frame"),
                              ("invalid frame format=%d size=%ux%u stride=%u slice-height=%u",
                               fi.format, fi.width, fi.height, fi.stride, fi.slice_height));
            posted = true;
            return GST_FLOW_ERROR;
        }
        GstVideoCodecFrame *frame = gst_video_decoder_get_frame(dec, static_cast<int>(pts));
        if (!frame) {
            GST_WARNING_OBJECT(self, "device frame dropped frame=%" G_GUINT64_FORMAT
                                     " reason='no pending frame'", pts);
            return GST_FLOW_OK;
        }
        GST_LOG_OBJECT(self, "frame out frame=%u size=%ux%u stride=%u memory=device",
                       frame->system_frame_number, fi.width, fi.height, fi.stride);
        return push_device(self, b, frame, fi);
    }
    if ((s = dxvnpu_buffer_view(b.get(), &data, &size))) {
        DXVN_ERROR(self, "Cannot read the decoded frame", "dxvnpu_buffer_view", s);
        posted = true;
        return GST_FLOW_ERROR;
    }
    const guint64 stride = fi.stride, rows = fi.slice_height;
    if (!data || fi.format != DXVNPU_COLOR_YUV420SP || fi.width == 0 || fi.height == 0 ||
        stride < fi.width || rows < fi.height || fi.width > G_MAXINT || fi.height > G_MAXINT ||
        size < stride * rows + stride * ((fi.height + 1) / 2)) {
        GST_ELEMENT_ERROR(self, STREAM, DECODE, ("DEEPX vnpu returned an invalid frame"),
                          ("invalid frame format=%d size=%ux%u stride=%u slice-height=%u "
                           "payload=%zu", fi.format, fi.width, fi.height, fi.stride,
                           fi.slice_height, size));
        posted = true;
        return GST_FLOW_ERROR;
    }

    GstVideoCodecFrame *frame = gst_video_decoder_get_frame(dec, static_cast<int>(pts));
    if (!frame) {
        GST_WARNING_OBJECT(self, "device frame dropped frame=%" G_GUINT64_FORMAT
                                 " reason='no pending frame'", pts);
        return GST_FLOW_OK;
    }
    GST_LOG_OBJECT(self, "frame out frame=%u size=%ux%u stride=%u slice-height=%u memory=system",
                   frame->system_frame_number, fi.width, fi.height, fi.stride, fi.slice_height);

    GstVideoCodecState *st = gst_video_decoder_get_output_state(dec);
    if (!st || GST_VIDEO_INFO_WIDTH(&st->info) != static_cast<gint>(fi.width) ||
        GST_VIDEO_INFO_HEIGHT(&st->info) != static_cast<gint>(fi.height)) {
        GST_INFO_OBJECT(self, "output renegotiated size=%ux%u", fi.width, fi.height);
        if (st)
            gst_video_codec_state_unref(st);
        st = set_output(self, fi.width, fi.height);
    }
    /* GstVideoDecoder < 1.18 allocates from a NULL pool when the first negotiation fails,
     * e.g. the src pad is flushing because the first frame came out during teardown */
    GstPad *srcpad = GST_VIDEO_DECODER_SRC_PAD(dec);
    if (!gst_pad_has_current_caps(srcpad) && !gst_video_decoder_negotiate(dec)) {
        GstFlowReturn nret = GST_PAD_IS_FLUSHING(srcpad) ? GST_FLOW_FLUSHING
                                                         : GST_FLOW_NOT_NEGOTIATED;
        GST_DEBUG_OBJECT(self, "output negotiation failed flow=%s", gst_flow_get_name(nret));
        gst_video_codec_state_unref(st);
        gst_video_decoder_release_frame(dec, frame);
        return nret;
    }
    GstFlowReturn ret = gst_video_decoder_allocate_output_frame(dec, frame);
    if (ret != GST_FLOW_OK) {
        GST_DEBUG_OBJECT(self, "output allocation failed flow=%s", gst_flow_get_name(ret));
        gst_video_codec_state_unref(st);
        gst_video_decoder_release_frame(dec, frame);
        return ret;
    }
    GstVideoFrame vf;
    if (!gst_video_frame_map(&vf, &st->info, frame->output_buffer, GST_MAP_WRITE)) {
        GST_ELEMENT_ERROR(self, RESOURCE, WRITE, ("Cannot map the output frame"),
                          ("output map failed size=%ux%u", fi.width, fi.height));
        gst_video_codec_state_unref(st);
        gst_video_decoder_release_frame(dec, frame);
        posted = true;
        return GST_FLOW_ERROR;
    }
    gst_video_codec_state_unref(st);
    const auto *src = static_cast<const guint8 *>(data);
    const gsize row_bytes = (fi.width + 1) & ~1u;
    for (guint plane = 0; plane < 2; plane++) {
        auto *dst = static_cast<guint8 *>(GST_VIDEO_FRAME_PLANE_DATA(&vf, plane));
        const gint dstride = GST_VIDEO_FRAME_PLANE_STRIDE(&vf, plane);
        const guint8 *s0 = plane ? src + stride * rows : src;
        const guint h = plane ? (fi.height + 1) / 2 : fi.height;
        const gsize n = MIN(row_bytes, static_cast<gsize>(dstride));
        for (guint r = 0; r < h; r++)
            std::memcpy(dst + static_cast<gsize>(r) * dstride, s0 + r * stride, n);
    }
    gst_video_frame_unmap(&vf);
    b.reset();

    drop_stale(dec, frame->system_frame_number);
    ret = gst_video_decoder_finish_frame(dec, frame);
    if (ret != GST_FLOW_OK)
        GST_DEBUG_OBJECT(self, "finish frame flow=%s", gst_flow_get_name(ret));
    return ret;
}

static void output_loop(gpointer data) noexcept
{
    auto *self = GST_DXVNPUDEC(data);
    Impl *p = self->impl;
    GstFlowReturn ret = GST_FLOW_OK;
    bool eos = false, posted = false;
    GstPad *srcpad = GST_VIDEO_DECODER_SRC_PAD(self);
    /* pad deactivation joins this task, so a flushing src pad must end it too */
    while (!p->stop && !GST_PAD_IS_FLUSHING(srcpad)) {
        dxvn::Buffer b;
        dxvnpu_status_t s = dxvnpu_pipeline_get_buffer(p->pl, b.out(), dxvn::kPollMs);
        if (s == DXVNPU_TIMEOUT)
            continue;
        if (s == DXVNPU_END_OF_STREAM) {
            GST_DEBUG_OBJECT(self, "device eos");
            eos = true;
            break;
        }
        if (s != DXVNPU_OK || !b) {
            bool post = false;
            if (!p->stop) {
                /* claimed under the lock: handle_frame may be posting the device stall */
                std::lock_guard<dxs::Mutex> lk(p->lock);
                post = !p->posted;
                p->posted = posted = true;
            }
            if (post)
                DXVN_ERROR(self, "Decoding failed", "dxvnpu_pipeline_get_buffer",
                           s ? s : DXVNPU_ERROR_NULL_POINTER);
            ret = GST_FLOW_ERROR;
            break;
        }
        GST_TRACE_OBJECT(self, "device output received");
        p->pushing = true;
        GST_VIDEO_DECODER_STREAM_LOCK(self);
        ret = push_output(self, b, posted);
        GST_VIDEO_DECODER_STREAM_UNLOCK(self);
        p->pushing = false;
        if (ret != GST_FLOW_OK)
            break;
        std::lock_guard<dxs::Mutex> lk(p->lock);
        p->progress++;
        p->cond.notify_all();
    }
    if (ret == GST_FLOW_OK && !eos)
        ret = GST_FLOW_FLUSHING;
    GST_DEBUG_OBJECT(self, "task paused flow=%s eos=%d", gst_flow_get_name(ret), eos);
    {
        std::lock_guard<dxs::Mutex> lk(p->lock);
        p->flow = ret;
        p->posted = p->posted || posted;
        p->hw_eos = eos;
        p->cond.notify_all();
    }
    gst_pad_pause_task(GST_VIDEO_DECODER_SRC_PAD(self));
}

static gint least_used_device() noexcept
{
    uint64_t n = 0;
    if (dxvnpu_get_device_count(&n) != DXVNPU_OK || n == 0)
        return -1;
    gint best = 0;
    for (gint i = 1; i < kMaxDevices && static_cast<uint64_t>(i) < n; i++)
        if (g_decoders[i].load() < g_decoders[best].load())
            best = i;
    return best;
}

/* device-id, else the one the dxinfers downstream need, else the least used */
static gint pick_device(GstDxVnpuDec *self) noexcept
{
    Impl *p = self->impl;
    GST_OBJECT_LOCK(self);
    const gint id = p->device_id;
    GST_OBJECT_UNLOCK(self);
    if (id >= 0)
        return id;
    if (p->device_out && p->want_dev >= 0)
        return p->want_dev;
    return least_used_device();
}

/* stream lock held */
static bool create_pipeline(GstDxVnpuDec *self) noexcept
{
    Impl *p = self->impl;
    const gint device = pick_device(self);

    dxvn::Config cfg;
    const char *what = "dxvnpu_decoder_config_create";
    dxvnpu_status_t s = dxvnpu_decoder_config_create(cfg.out());
    if (!s && (what = "dxvnpu_decoder_config_set_codec"))
        s = dxvnpu_decoder_config_set_codec(cfg.get(), p->codec);
    if (!s && (what = "dxvnpu_decoder_config_set_frame_mode"))
        s = dxvnpu_decoder_config_set_frame_mode(cfg.get(), 1);
    if (!s && (what = "dxvnpu_decoder_config_set_stream_size"))
        s = dxvnpu_decoder_config_set_stream_size(cfg.get(), p->width, p->height);
    if (!s && p->device_out && (what = "dxvnpu_config_set_device_buffer_mode"))
        s = dxvnpu_config_set_device_buffer_mode(cfg.get(), 0, 1);
    if (!s && (what = "dxvnpu_pipeline_create"))
        s = dxvnpu_pipeline_create(&p->pl, cfg.get(), DXVNPU_PIPELINE_FLAG_NONE, device);
    if (s) {
        DXVN_ERROR(self, "Cannot create the decoder", what, s);
        return false;
    }
    gint32 dev = -1;
    dxvnpu_pipeline_get_device_id(p->pl, &dev);
    p->pl_device = p->device_out;
    p->pl_dev_id = dev;
    if (dev >= 0 && dev < kMaxDevices)
        g_decoders[dev]++;
    GST_INFO_OBJECT(self, "decoder created codec=%s size=%dx%d device=%d memory=%s",
                    p->codec == DXVNPU_CODEC_H265 ? "h265" : "h264", p->width, p->height, dev,
                    p->pl_device ? "device" : "system");

    p->eos_sent = false;
    p->lost = 0;
    p->stop = false;
    {
        std::lock_guard<dxs::Mutex> lk(p->lock);
        p->flow = GST_FLOW_OK;
        p->posted = p->returned = false;
        p->hw_eos = false;
    }
    if (!gst_pad_start_task(GST_VIDEO_DECODER_SRC_PAD(self), output_loop, self, nullptr)) {
        GST_ELEMENT_ERROR(self, RESOURCE, FAILED, ("Cannot start the output task"),
                          ("task start failed"));
        dxvnpu_pipeline_destroy(&p->pl);
        return false;
    }
    p->task = true;
    if (p->pl_device)
        p->owner = dxvn_owner_new(p->pl);
    return true;
}

/* stream lock held; sends EOS to the device and waits until every frame is out. At EOS a
 * fatal task flow upstream never saw is posted here, like queue does */
static GstFlowReturn drain(GstDxVnpuDec *self, bool at_eos, bool *stalled_out = nullptr) noexcept
{
    Impl *p = self->impl;
    if (!p->pl)
        return GST_FLOW_OK;
    GstFlowReturn ret = GST_FLOW_OK;
    if (!p->eos_sent) {
        dxvnpu_status_t s = dxvnpu_pipeline_put_eos(p->pl);
        if (s) {
            DXVN_ERROR(self, "Cannot drain the decoder", "dxvnpu_pipeline_put_eos", s);
            ret = GST_FLOW_ERROR;
        }
        p->eos_sent = true;
    }
    bool stalled = false, lost = false;
    if (ret == GST_FLOW_OK) {
        GST_DEBUG_OBJECT(self, "drain started eos=%d", at_eos);
        GST_VIDEO_DECODER_STREAM_UNLOCK(self);
        std::unique_lock<dxs::Mutex> lk(p->lock);
        while (!p->hw_eos && p->flow == GST_FLOW_OK && !p->flushing) {
            const guint64 seen = p->progress;
            if (!p->cond.wait_until(lk, dxs::deadline_ms(dxvn::kDrainStallMs), [p, seen] {
                    return p->hw_eos || p->flow != GST_FLOW_OK || p->flushing ||
                           p->progress != seen;
                })) {
                stalled = true;
                break;
            }
        }
        ret = p->flushing ? GST_FLOW_FLUSHING : p->flow;
        lost = !p->flushing && flow_is_fatal(p->flow) && !p->posted && !p->returned;
        lk.unlock();
        GST_VIDEO_DECODER_STREAM_LOCK(self);
    }
    if (stalled) {
        GST_ELEMENT_WARNING(self, STREAM, DECODE, ("DEEPX vnpu decoder did not drain"),
                            ("drain stalled waited=%" G_GINT64_FORMAT "ms", dxvn::kDrainStallMs));
        ret = GST_FLOW_OK;
    }
    if (stalled_out)
        *stalled_out = stalled;
    GST_DEBUG_OBJECT(self, "drained flow=%s", gst_flow_get_name(ret));
    if (at_eos && lost)
        GST_ELEMENT_FLOW_ERROR(self, ret);
    /* the device pipeline is done after EOS; the next frame creates a new one */
    destroy_pipeline(self, true);
    p->need_key = true;
    if (ret != GST_FLOW_FLUSHING)
        release_pending(GST_VIDEO_DECODER(self));
    return ret;
}

static gboolean gst_dxvnpudec_open(GstVideoDecoder *dec) noexcept
{
    auto *self = GST_DXVNPUDEC(dec);
    GST_OBJECT_LOCK(self);
    const gint id = self->impl->device_id;
    GST_OBJECT_UNLOCK(self);
    DXVN_OPEN_CHECK(self, id);
    GST_DEBUG_OBJECT(self, "device check passed");
    return TRUE;
}

static gboolean gst_dxvnpudec_start(GstVideoDecoder *dec) noexcept
{
    auto *self = GST_DXVNPUDEC(dec);
    self->impl->flushing = false;
    return TRUE;
}

static gboolean gst_dxvnpudec_stop(GstVideoDecoder *dec) noexcept
{
    auto *self = GST_DXVNPUDEC(dec);
    Impl *p = self->impl;
    destroy_pipeline(self, false);
    p->need_key = false;
    g_clear_pointer(&p->in_state, gst_video_codec_state_unref);
    p->codec = DXVNPU_CODEC_UNKNOWN;
    p->width = p->height = 0;
    p->device_out = false;
    return TRUE;
}

/* device frames go out only to a peer that explicitly asks for them in this size; dxinfer
 * drops the feature for sizes its backend cannot scale */
static bool wants_device(GstDxVnpuDec *self, gint w, gint h) noexcept
{
    GstPad *src = GST_VIDEO_DECODER_SRC_PAD(self);
    GstCaps *peer = gst_pad_peer_query_caps(src, nullptr);
    bool want = dxs_vnpu_caps_any_feature(peer);
    if (peer)
        gst_caps_unref(peer);
    if (want) {
        /* filtered separately: an ANY peer would echo the filter back */
        GstCaps *filter = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "NV12",
                                              "width", G_TYPE_INT, w, "height", G_TYPE_INT, h,
                                              nullptr);
        gst_caps_set_features(filter, 0, gst_caps_features_new(DXS_VNPU_CAPS_FEATURE, nullptr));
        peer = gst_pad_peer_query_caps(src, filter);
        gst_caps_unref(filter);
        want = dxs_vnpu_caps_any_feature(peer);
        if (peer)
            gst_caps_unref(peer);
    }
    GST_INFO_OBJECT(self, "output memory chosen size=%dx%d memory=%s", w, h,
                    want ? DXS_VNPU_CAPS_FEATURE : "system");
    return want;
}

/* one relay per device-capable dxinfer downstream (a tee forwards to every branch), and the
 * device they need */
static guint count_relays(GstDxVnpuDec *self, gint *device) noexcept
{
    GstQuery *q = dxs_vnpu_consumers_query_new();
    gst_pad_peer_query(GST_VIDEO_DECODER_SRC_PAD(self), q);
    const guint n = std::max(1u, dxs_vnpu_consumers_query_count(q));
    *device = dxs_vnpu_consumers_query_device(q);
    gst_query_unref(q);
    GST_INFO_OBJECT(self, "relays counted relays=%u downstream-device=%d", n, *device);
    return n;
}

static gboolean gst_dxvnpudec_decide_allocation(GstVideoDecoder *dec, GstQuery *q) noexcept
{
    /* device frames never come from a pool; keep the base class from using a peer one */
    if (GST_DXVNPUDEC(dec)->impl->device_out)
        while (gst_query_get_n_allocation_pools(q) > 0)
            gst_query_remove_nth_allocation_pool(q, 0);
    return GST_VIDEO_DECODER_CLASS(gst_dxvnpudec_parent_class)->decide_allocation(dec, q);
}

static gboolean gst_dxvnpudec_set_format(GstVideoDecoder *dec, GstVideoCodecState *state) noexcept
{
    auto *self = GST_DXVNPUDEC(dec);
    Impl *p = self->impl;
    const GstStructure *st = gst_caps_get_structure(state->caps, 0);
    const dxvnpu_codec_t codec =
        gst_structure_has_name(st, "video/x-h265") ? DXVNPU_CODEC_H265 : DXVNPU_CODEC_H264;
    gint w = 0, h = 0;
    if (!gst_structure_get_int(st, "width", &w) || !gst_structure_get_int(st, "height", &h) ||
        w <= 0 || h <= 0) {
        GST_ELEMENT_ERROR(self, STREAM, FORMAT, ("Input caps have no frame size"),
                          ("caps refused caps=%" GST_PTR_FORMAT, state->caps));
        return FALSE;
    }
    GST_DEBUG_OBJECT(self, "caps set caps=%" GST_PTR_FORMAT, state->caps);
    const bool device_out = wants_device(self, w, h);
    gint want = -1;
    const guint relays = device_out ? count_relays(self, &want) : 1;
    if (device_out) {
        GST_OBJECT_LOCK(self);
        const gint id = p->device_id;
        GST_OBJECT_UNLOCK(self);
        /* device frames are relayed only on their device */
        if (want == DXS_VNPU_DEVICE_CONFLICT) {
            GST_ELEMENT_ERROR(self, CORE, NEGOTIATION,
                              ("The dxinfer elements downstream need different devices"),
                              ("device conflict reason='device frames cannot reach both, set the "
                               "same device-id'"));
            return FALSE;
        }
        if (id >= 0 && want >= 0 && id != want) {
            GST_ELEMENT_ERROR(self, CORE, NEGOTIATION, ("Decoder and dxinfer on different devices"),
                              ("device mismatch device-id=%d downstream-device=%d", id, want));
            return FALSE;
        }
    }

    if (p->pl && (codec != p->codec || w != p->width || h != p->height ||
                  device_out != p->pl_device ||
                  (device_out && want >= 0 && want != p->pl_dev_id))) {
        GST_INFO_OBJECT(self, "stream changed size=%dx%d reason='recreating the device pipeline'",
                        w, h);
        if (drain(self, false) == GST_FLOW_ERROR)
            return FALSE;
    }
    p->codec = codec;
    p->width = w;
    p->height = h;
    if (p->in_state)
        gst_video_codec_state_unref(p->in_state);
    p->in_state = gst_video_codec_state_ref(state);
    p->device_out = device_out;
    p->relays = relays;
    p->want_dev = want;

    GstVideoCodecState *out = set_output(self, w, h);
    GstClockTime frame = GST_VIDEO_INFO_FPS_N(&out->info) > 0
                             ? gst_util_uint64_scale(GST_SECOND, GST_VIDEO_INFO_FPS_D(&out->info),
                                                     GST_VIDEO_INFO_FPS_N(&out->info))
                             : 0;
    gst_video_codec_state_unref(out);
    gst_video_decoder_set_latency(dec, frame * kDeviceDepth, frame * kDeviceDepth);
    return TRUE;
}

/* B-7: a RECONFIGURE from a dxinfer that no longer takes device frames. Re-sending the device
 * caps would fail; the next handle_frame drains and recreates the pipeline in host mode */
static gboolean gst_dxvnpudec_negotiate(GstVideoDecoder *dec) noexcept
{
    auto *self = GST_DXVNPUDEC(dec);
    Impl *p = self->impl;
    if (p->device_out && p->in_state && !wants_device(self, p->width, p->height)) {
        p->to_host = true;
        return TRUE;
    }
    return GST_VIDEO_DECODER_CLASS(gst_dxvnpudec_parent_class)->negotiate(dec);
}

/* handle_frame, stream lock released: true once the device alone kept the input waiting
 * kDrainStallMs. Frames held downstream may be all the device can decode into */
static bool device_stalled(GstDxVnpuDec *self, DxvnPipelineOwner *owner,
                           dxvn::StallClock &clk) noexcept
{
    Impl *p = self->impl;
    guint64 progress;
    {
        std::lock_guard<dxs::Mutex> lk(p->lock);
        progress = p->progress;
    }
    return clk.expired(!p->pushing && dxvn_owner_frames(owner) == 0, progress);
}

static GstFlowReturn gst_dxvnpudec_handle_frame(GstVideoDecoder *dec,
                                                GstVideoCodecFrame *frame) noexcept
{
    auto *self = GST_DXVNPUDEC(dec);
    Impl *p = self->impl;
    GstFlowReturn ret;
    {
        std::lock_guard<dxs::Mutex> lk(p->lock);
        ret = p->flow;
        p->returned = ret != GST_FLOW_OK;
    }
    if (ret != GST_FLOW_OK) {
        GST_DEBUG_OBJECT(self, "frame refused flow=%s", gst_flow_get_name(ret));
        gst_video_decoder_release_frame(dec, frame);
        return ret;
    }
    if (p->flushing) {
        gst_video_decoder_release_frame(dec, frame);
        return GST_FLOW_FLUSHING;
    }
    /* at a sync point, so the new pipeline starts on a decodable frame */
    if (p->to_host && GST_VIDEO_CODEC_FRAME_IS_SYNC_POINT(frame) && p->in_state) {
        p->to_host = false;
        GST_INFO_OBJECT(self, "output renegotiated frame=%u reason='downstream refused device "
                        "frames'", frame->system_frame_number);
        GstVideoCodecState *in = gst_video_codec_state_ref(p->in_state);
        p->keep = frame;
        const gboolean ok = gst_dxvnpudec_set_format(dec, in);
        p->keep = nullptr;
        gst_video_codec_state_unref(in);
        if (!ok) {
            gst_video_decoder_release_frame(dec, frame);
            return GST_FLOW_NOT_NEGOTIATED;
        }
    }
    /* the new device pipeline outputs nothing until a keyframe; said once per drain */
    if (p->need_key) {
        p->need_key = false;
        if (!GST_VIDEO_CODEC_FRAME_IS_SYNC_POINT(frame))
            GST_ELEMENT_WARNING(self, STREAM, DECODE,
                                ("No keyframe after a drain, frames are lost until the next one"),
                                ("drain resumed without keyframe frame=%u",
                                 frame->system_frame_number));
    }
    if (!p->pl && !create_pipeline(self)) {
        gst_video_decoder_release_frame(dec, frame);
        return GST_FLOW_ERROR;
    }

    GstMapInfo map;
    if (!gst_buffer_map(frame->input_buffer, &map, GST_MAP_READ)) {
        GST_ELEMENT_ERROR(self, RESOURCE, READ, ("Cannot map the input buffer"),
                          ("input map failed frame=%u", frame->system_frame_number));
        gst_video_decoder_release_frame(dec, frame);
        return GST_FLOW_ERROR;
    }
    const guint32 sfn = frame->system_frame_number;
    GST_LOG_OBJECT(self, "frame in frame=%u bytes=%" G_GSIZE_FORMAT " pts=%" GST_TIME_FORMAT, sfn,
                   map.size, GST_TIME_ARGS(frame->pts));
    dxvnpu_pipeline_t pl = p->pl;
    DxvnPipelineOwner *owner = p->owner;

    /* the output task needs the stream lock while the device may block us */
    GST_VIDEO_DECODER_STREAM_UNLOCK(self);
    dxvn::Buffer in;
    const char *what = "dxvnpu_pipeline_acquire_input_buffer";
    dxvnpu_status_t s;
    dxvn::StallClock clk;
    bool stalled = false;
    while ((s = dxvnpu_pipeline_acquire_input_buffer(pl, in.out(), dxvn::kPollMs)) ==
               DXVNPU_TIMEOUT &&
           !halted(p) && !(stalled = device_stalled(self, owner, clk)))
        ;
    if (!s && (what = "dxvnpu_buffer_set_data"))
        s = dxvnpu_buffer_set_data(in.get(), map.data, map.size);
    if (!s && (what = "dxvnpu_buffer_set_pts"))
        s = dxvnpu_buffer_set_pts(in.get(), sfn);
    if (!s) {
        what = "dxvnpu_pipeline_put_buffer";
        bool warned = false;
        while ((s = dxvnpu_pipeline_put_buffer(pl, in.get(), dxvn::kPollMs)) == DXVNPU_TIMEOUT ||
               dxvn::is_thermal(s)) {
            if (halted(p))
                break;
            if (s == DXVNPU_TIMEOUT && (stalled = device_stalled(self, owner, clk)))
                break;
            if (dxvn::is_thermal(s)) {
                clk.reset();
                if (!warned)
                    GST_ELEMENT_WARNING(self, RESOURCE, BUSY, ("DEEPX device is too hot"),
                                        ("throttling until it cools down"));
                warned = true;
                g_usleep(dxvn::kPollMs * 1000);
            }
        }
    }
    in.reset();
    GST_VIDEO_DECODER_STREAM_LOCK(self);
    gst_buffer_unmap(frame->input_buffer, &map);

    if (p->flushing) {
        gst_video_decoder_release_frame(dec, frame);
        return GST_FLOW_FLUSHING;
    }
    if (s && halted(p)) {
        gst_video_decoder_release_frame(dec, frame);
        std::lock_guard<dxs::Mutex> lk(p->lock);
        p->returned = p->flow != GST_FLOW_OK;
        return p->flow;
    }
    if (stalled) {
        /* refuses the next frames; the ERROR is posted by whoever claims posted first, so
         * neither the output task nor the drain posts another one */
        bool post;
        {
            std::lock_guard<dxs::Mutex> lk(p->lock);
            p->flow = GST_FLOW_ERROR;
            post = !p->posted;
            p->posted = p->returned = true;
        }
        if (post)
            DXVN_STALL_ERROR(self, what);
        gst_video_decoder_release_frame(dec, frame);
        return GST_FLOW_ERROR;
    }
    if (s) {
        DXVN_ERROR(self, "Cannot feed the decoder", what, s);
        gst_video_decoder_release_frame(dec, frame);
        return GST_FLOW_ERROR;
    }
    GST_TRACE_OBJECT(self, "frame queued frame=%u", sfn);
    gst_video_codec_frame_unref(frame);
    std::lock_guard<dxs::Mutex> lk(p->lock);
    ret = p->flow == GST_FLOW_FLUSHING && !p->flushing ? GST_FLOW_OK : p->flow;
    p->returned = ret != GST_FLOW_OK;
    return ret;
}

static GstFlowReturn gst_dxvnpudec_finish(GstVideoDecoder *dec) noexcept
{
    return drain(GST_DXVNPUDEC(dec), true);
}

static GstFlowReturn gst_dxvnpudec_drain(GstVideoDecoder *dec) noexcept
{
    return drain(GST_DXVNPUDEC(dec), false);
}

static gboolean gst_dxvnpudec_flush(GstVideoDecoder *dec) noexcept
{
    auto *self = GST_DXVNPUDEC(dec);
    GST_DEBUG_OBJECT(self, "flush");
    destroy_pipeline(self, true);
    self->impl->flushing = false;
    self->impl->need_key = false;
    return TRUE;
}

static gboolean gst_dxvnpudec_sink_event(GstVideoDecoder *dec, GstEvent *ev) noexcept
{
    auto *self = GST_DXVNPUDEC(dec);
    if (GST_EVENT_TYPE(ev) == GST_EVENT_FLUSH_START) {
        self->impl->flushing = true;
        wake(self->impl);
    }
    return GST_VIDEO_DECODER_CLASS(gst_dxvnpudec_parent_class)->sink_event(dec, ev);
}

/* GstVideoDecoder forwards DRAIN at once. Every accepted frame goes out first; a flush, stop,
 * stall or failed push ends the wait and the query returns FALSE */
static gboolean gst_dxvnpudec_sink_query(GstVideoDecoder *dec, GstQuery *q) noexcept
{
    auto *self = GST_DXVNPUDEC(dec);
    if (GST_QUERY_TYPE(q) == GST_QUERY_DRAIN) {
        GST_VIDEO_DECODER_STREAM_LOCK(self);
        bool drained = false, stalled = false;
        /* not after a task error: it stays for handle_frame to return upstream */
        if (!halted(self->impl))
            drained = drain(self, false, &stalled) == GST_FLOW_OK && !stalled;
        GST_VIDEO_DECODER_STREAM_UNLOCK(self);
        GST_DEBUG_OBJECT(self, "drain query %s", drained ? "drained" : "interrupted");
        if (!drained)
            return FALSE;
    }
    return GST_VIDEO_DECODER_CLASS(gst_dxvnpudec_parent_class)->sink_query(dec, q);
}

static GstStateChangeReturn gst_dxvnpudec_change_state(GstElement *e, GstStateChange t) noexcept
{
    auto *self = GST_DXVNPUDEC(e);
    /* unblock handle_frame/finish before the pads deactivate */
    if (t == GST_STATE_CHANGE_PAUSED_TO_READY) {
        self->impl->flushing = true;
        self->impl->stop = true;
        wake(self->impl);
    }
    return GST_ELEMENT_CLASS(gst_dxvnpudec_parent_class)->change_state(e, t);
}

static void gst_dxvnpudec_set_property(GObject *obj, guint id, const GValue *v,
                                       GParamSpec *ps) noexcept
{
    auto *self = GST_DXVNPUDEC(obj);
    switch (id) {
    case PROP_DEVICE_ID:
        GST_OBJECT_LOCK(self);
        self->impl->device_id = g_value_get_int(v);
        GST_OBJECT_UNLOCK(self);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
    }
}

static void gst_dxvnpudec_get_property(GObject *obj, guint id, GValue *v, GParamSpec *ps) noexcept
{
    auto *self = GST_DXVNPUDEC(obj);
    switch (id) {
    case PROP_DEVICE_ID:
        GST_OBJECT_LOCK(self);
        g_value_set_int(v, self->impl->device_id);
        GST_OBJECT_UNLOCK(self);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
    }
}

static void gst_dxvnpudec_finalize(GObject *obj) noexcept
{
    auto *self = GST_DXVNPUDEC(obj);
    if (self->impl->pl)
        dxvnpu_pipeline_destroy(&self->impl->pl);
    g_clear_pointer(&self->impl->in_state, gst_video_codec_state_unref);
    delete self->impl;
    G_OBJECT_CLASS(gst_dxvnpudec_parent_class)->finalize(obj);
}

static void gst_dxvnpudec_class_init(GstDxVnpuDecClass *klass)
{
    GObjectClass *oc = G_OBJECT_CLASS(klass);
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GstVideoDecoderClass *dc = GST_VIDEO_DECODER_CLASS(klass);

    GST_DEBUG_CATEGORY_INIT(dxvnpudec_debug, "dxvnpudec", 0, "DX-Stream vnpu video decoder");
    dxvn_debug_category();
    oc->set_property = gst_dxvnpudec_set_property;
    oc->get_property = gst_dxvnpudec_get_property;
    oc->finalize = gst_dxvnpudec_finalize;
    g_object_class_install_property(
        oc, PROP_DEVICE_ID,
        g_param_spec_int("device-id", "Device ID", "DEEPX device index (-1 = automatic)", -1,
                         G_MAXINT8, -1,
                         static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                                  GST_PARAM_MUTABLE_READY)));

    gst_element_class_add_pad_template(
        ec, gst_pad_template_new("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
                                 gst_caps_from_string(SINK_CAPS)));
    gst_element_class_add_pad_template(
        ec, gst_pad_template_new("src", GST_PAD_SRC, GST_PAD_ALWAYS,
                                 gst_caps_from_string(SRC_CAPS)));
    gst_element_class_set_static_metadata(ec, "DEEPX vnpu video decoder",
                                          "Codec/Decoder/Video/Hardware",
                                          "Decodes H.264/H.265 to NV12 on a DEEPX device",
                                          "DEEPX");
    ec->change_state = gst_dxvnpudec_change_state;

    dc->open = gst_dxvnpudec_open;
    dc->start = gst_dxvnpudec_start;
    dc->stop = gst_dxvnpudec_stop;
    dc->set_format = gst_dxvnpudec_set_format;
    dc->negotiate = gst_dxvnpudec_negotiate;
    dc->handle_frame = gst_dxvnpudec_handle_frame;
    dc->finish = gst_dxvnpudec_finish;
    dc->drain = gst_dxvnpudec_drain;
    dc->flush = gst_dxvnpudec_flush;
    dc->sink_event = gst_dxvnpudec_sink_event;
    dc->sink_query = gst_dxvnpudec_sink_query;
    dc->decide_allocation = gst_dxvnpudec_decide_allocation;
}

static void gst_dxvnpudec_init(GstDxVnpuDec *self)
{
    self->impl = new Impl;
    gst_video_decoder_set_packetized(GST_VIDEO_DECODER(self), TRUE);
    gst_video_decoder_set_needs_format(GST_VIDEO_DECODER(self), TRUE);
}
