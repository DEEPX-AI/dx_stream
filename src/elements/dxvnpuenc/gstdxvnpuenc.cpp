#include "gstdxvnpuenc.h"
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>
#include <gst/video/video.h>
#include "dxs_frame_check.h"
#include "dxs_sync.h"
#include "dxvnpu_common.h"

GST_DEBUG_CATEGORY_STATIC(dxvnpuenc_debug);
#define GST_CAT_DEFAULT dxvnpuenc_debug

enum { PROP_0, PROP_CODEC, PROP_BITRATE, PROP_DEVICE_ID };

#define DEFAULT_BITRATE 4096u

/* The runtime takes even sizes up to 8192. Below 14 columns or 66 rows the device
 * fails unpredictably (h265 restarts it, h264 drops frames without an error). */
#define SINK_CAPS                                                                    \
    "video/x-raw, format=(string)NV12, width=(int)[ 14, 8192, 2 ], "                 \
    "height=(int)[ 66, 8192, 2 ], framerate=(fraction)[ 0/1, 2147483647/1 ]"
#define SRC_CAPS                                                             \
    "video/x-h264, stream-format=(string)byte-stream, alignment=(string)au; " \
    "video/x-h265, stream-format=(string)byte-stream, alignment=(string)au"

constexpr guint32 kStaleWindow = 32;
/* measured ~3.2 frames (max 3.9) at 1080p30 */
constexpr guint kDeviceDepth = 5;

#define GST_TYPE_DXVNPUENC_CODEC (gst_dxvnpuenc_codec_get_type())
static GType gst_dxvnpuenc_codec_get_type()
{
    static gsize type = 0;
    static const GEnumValue values[] = {
        {DXVNPU_CODEC_H264, "H.264/AVC", "h264"},
        {DXVNPU_CODEC_H265, "H.265/HEVC", "h265"},
        {0, nullptr, nullptr},
    };
    if (g_once_init_enter(&type))
        g_once_init_leave(&type, g_enum_register_static("GstDxVnpuEncCodec", values));
    return type;
}

namespace {
struct Impl {
    /* object lock */
    dxvnpu_codec_t codec_prop = DXVNPU_CODEC_H264;
    guint bitrate = DEFAULT_BITRATE;
    gint device_id = -1;

    /* stream lock */
    dxvnpu_pipeline_t pl = nullptr;
    dxvnpu_codec_t codec = DXVNPU_CODEC_H264;
    GstVideoCodecState *in_state = nullptr;
    std::vector<guint8> staging;
    bool task = false;
    bool eos_sent = false;
    bool warned_force_key = false;

    std::atomic<bool> flushing{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> pushing{false}; /* the output task is in push_output */

    dxs::Mutex lock;
    dxs::Cond cond;
    GstFlowReturn flow = GST_FLOW_OK;
    bool posted = false;   /* the task posted the ERROR behind flow */
    bool returned = false; /* flow went upstream from handle_frame */
    bool hw_eos = false;
    guint64 progress = 0;
};
} // namespace

struct _GstDxVnpuEnc {
    GstVideoEncoder parent;
    Impl *impl;
};

G_DEFINE_TYPE(GstDxVnpuEnc, gst_dxvnpuenc, GST_TYPE_VIDEO_ENCODER)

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

static void stop_task(GstDxVnpuEnc *self, bool stream_locked) noexcept
{
    Impl *p = self->impl;
    if (!p->task)
        return;
    p->stop = true;
    wake(p);
    if (stream_locked)
        GST_VIDEO_ENCODER_STREAM_UNLOCK(self);
    gst_pad_stop_task(GST_VIDEO_ENCODER_SRC_PAD(self));
    if (stream_locked)
        GST_VIDEO_ENCODER_STREAM_LOCK(self);
    p->task = false;
    GST_DEBUG_OBJECT(self, "output task stopped");
}

static void destroy_pipeline(GstDxVnpuEnc *self, bool stream_locked) noexcept
{
    Impl *p = self->impl;
    stop_task(self, stream_locked);
    if (p->pl) {
        dxvnpu_pipeline_destroy(&p->pl);
        GST_DEBUG_OBJECT(self, "device pipeline destroyed");
    }
    p->eos_sent = false;
    std::lock_guard<dxs::Mutex> lk(p->lock);
    p->flow = GST_FLOW_OK;
    p->posted = p->returned = false;
    p->hw_eos = false;
}

static void drop_pending(GstVideoEncoder *enc, guint32 newest, bool all) noexcept
{
    GList *frames = gst_video_encoder_get_frames(enc);
    for (GList *l = frames; l; l = l->next) {
        auto *f = static_cast<GstVideoCodecFrame *>(l->data);
        const guint32 age = newest - f->system_frame_number;
        if (all || (age > kStaleWindow && age < G_MAXUINT32 / 2)) {
            GST_DEBUG_OBJECT(enc, "frame dropped frame=%u reason='never came out of the device'",
                             f->system_frame_number);
            /* finish_frame without output_buffer drops it */
            gst_video_encoder_finish_frame(enc, gst_video_codec_frame_ref(f));
        }
    }
    g_list_free_full(frames, reinterpret_cast<GDestroyNotify>(gst_video_codec_frame_unref));
}

static bool is_keyframe(dxvnpu_codec_t codec, const guint8 *d, gsize n) noexcept
{
    for (gsize i = 0; i + 3 < n; i++) {
        if (d[i] || d[i + 1] || d[i + 2] != 1)
            continue;
        const guint8 h = d[i + 3];
        if (codec == DXVNPU_CODEC_H265) {
            const guint t = (h >> 1) & 0x3f;
            if (t >= 16 && t <= 21)
                return true;
        } else if ((h & 0x1f) == 5) {
            return true;
        }
        i += 3;
    }
    return false;
}

/* stream lock held. posted: an ERROR was posted for the returned flow */
static GstFlowReturn push_output(GstDxVnpuEnc *self, dxvn::Buffer &b, bool &posted) noexcept
{
    GstVideoEncoder *enc = GST_VIDEO_ENCODER(self);
    dxvnpu_buffer_type_t type = DXVNPU_BUFFER_FRAME;
    uint64_t pts = 0;
    const void *data = nullptr;
    size_t size = 0;
    dxvnpu_status_t s;
    if ((s = dxvnpu_buffer_get_type(b.get(), &type))) {
        DXVN_ERROR(self, "Cannot read the encoded data", "dxvnpu_buffer_get_type", s);
        posted = true;
        return GST_FLOW_ERROR;
    }
    if (type != DXVNPU_BUFFER_BITSTREAM) {
        GST_WARNING_OBJECT(self, "output buffer ignored type=%d reason='not a bitstream'", type);
        return GST_FLOW_OK;
    }
    if ((s = dxvnpu_buffer_get_pts(b.get(), &pts))) {
        DXVN_ERROR(self, "Cannot read the encoded data", "dxvnpu_buffer_get_pts", s);
        posted = true;
        return GST_FLOW_ERROR;
    }
    if ((s = dxvnpu_buffer_view(b.get(), &data, &size))) {
        DXVN_ERROR(self, "Cannot read the encoded data", "dxvnpu_buffer_view", s);
        posted = true;
        return GST_FLOW_ERROR;
    }
    GstVideoCodecFrame *frame = gst_video_encoder_get_frame(enc, static_cast<int>(pts));
    if (!frame) {
        GST_WARNING_OBJECT(self, "device frame dropped frame=%" G_GUINT64_FORMAT
                                 " reason='no pending frame'", pts);
        return GST_FLOW_OK;
    }
    GST_LOG_OBJECT(self, "frame out frame=%u bytes=%zu", frame->system_frame_number, size);
    drop_pending(enc, frame->system_frame_number, false);
    if (!data || size == 0) {
        GST_DEBUG_OBJECT(self, "frame skipped frame=%u reason='device gave no data'",
                         frame->system_frame_number);
        return gst_video_encoder_finish_frame(enc, frame);
    }
    frame->output_buffer = gst_video_encoder_allocate_output_buffer(enc, size);
    gst_buffer_fill(frame->output_buffer, 0, data, size);
    if (is_keyframe(self->impl->codec, static_cast<const guint8 *>(data), size))
        GST_VIDEO_CODEC_FRAME_SET_SYNC_POINT(frame);
    else
        GST_VIDEO_CODEC_FRAME_UNSET_SYNC_POINT(frame);
    b.reset();
    GstFlowReturn ret = gst_video_encoder_finish_frame(enc, frame);
    if (ret != GST_FLOW_OK)
        GST_DEBUG_OBJECT(self, "finish frame flow=%s", gst_flow_get_name(ret));
    return ret;
}

static void output_loop(gpointer data) noexcept
{
    auto *self = GST_DXVNPUENC(data);
    Impl *p = self->impl;
    GstFlowReturn ret = GST_FLOW_OK;
    bool eos = false, posted = false;
    GstPad *srcpad = GST_VIDEO_ENCODER_SRC_PAD(self);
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
                DXVN_ERROR(self, "Encoding failed", "dxvnpu_pipeline_get_buffer",
                           s ? s : DXVNPU_ERROR_NULL_POINTER);
            ret = GST_FLOW_ERROR;
            break;
        }
        GST_TRACE_OBJECT(self, "device output received");
        p->pushing = true;
        GST_VIDEO_ENCODER_STREAM_LOCK(self);
        ret = push_output(self, b, posted);
        GST_VIDEO_ENCODER_STREAM_UNLOCK(self);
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
    gst_pad_pause_task(GST_VIDEO_ENCODER_SRC_PAD(self));
}

static guint fps_of(const GstVideoInfo *info) noexcept
{
    if (GST_VIDEO_INFO_FPS_N(info) <= 0 || GST_VIDEO_INFO_FPS_D(info) <= 0)
        return 30;
    const gint fps = (GST_VIDEO_INFO_FPS_N(info) + GST_VIDEO_INFO_FPS_D(info) / 2) /
                     GST_VIDEO_INFO_FPS_D(info);
    return fps > 0 ? fps : 1;
}

/* stream lock held */
static bool create_pipeline(GstDxVnpuEnc *self) noexcept
{
    Impl *p = self->impl;
    GST_OBJECT_LOCK(self);
    const guint bitrate = p->bitrate;
    const gint device = p->device_id;
    GST_OBJECT_UNLOCK(self);
    const GstVideoInfo *info = &p->in_state->info;
    const guint w = GST_VIDEO_INFO_WIDTH(info), h = GST_VIDEO_INFO_HEIGHT(info);
    const guint fps = fps_of(info);

    dxvn::Config cfg;
    const char *what = "dxvnpu_encoder_config_create";
    dxvnpu_status_t s = dxvnpu_encoder_config_create(cfg.out());
    if (!s && (what = "dxvnpu_encoder_config_set_codec"))
        s = dxvnpu_encoder_config_set_codec(cfg.get(), p->codec);
    if (!s && (what = "dxvnpu_encoder_config_set_input_format"))
        s = dxvnpu_encoder_config_set_input_format(cfg.get(), w, h, DXVNPU_COLOR_YUV420SP);
    if (!s && (what = "dxvnpu_encoder_config_set_framerate"))
        s = dxvnpu_encoder_config_set_framerate(cfg.get(), fps);
    if (!s && (what = "dxvnpu_encoder_config_set_bitrate_kbps"))
        s = dxvnpu_encoder_config_set_bitrate_kbps(cfg.get(), bitrate);
    if (!s && (what = "dxvnpu_pipeline_create"))
        s = dxvnpu_pipeline_create(&p->pl, cfg.get(), DXVNPU_PIPELINE_FLAG_NONE, device);
    if (s) {
        DXVN_ERROR(self, "Cannot create the encoder", what, s);
        return false;
    }
    gint32 dev = -1;
    dxvnpu_pipeline_get_device_id(p->pl, &dev);
    GST_INFO_OBJECT(self, "encoder created codec=%s size=%ux%u fps=%u bitrate=%ukbps device=%d",
                    p->codec == DXVNPU_CODEC_H265 ? "h265" : "h264", w, h, fps, bitrate, dev);

    p->eos_sent = false;
    p->stop = false;
    {
        std::lock_guard<dxs::Mutex> lk(p->lock);
        p->flow = GST_FLOW_OK;
        p->posted = p->returned = false;
        p->hw_eos = false;
    }
    if (!gst_pad_start_task(GST_VIDEO_ENCODER_SRC_PAD(self), output_loop, self, nullptr)) {
        GST_ELEMENT_ERROR(self, RESOURCE, FAILED, ("Cannot start the output task"),
                          ("task start failed"));
        dxvnpu_pipeline_destroy(&p->pl);
        return false;
    }
    p->task = true;
    return true;
}

/* stream lock held. At EOS a fatal task flow upstream never saw is posted here, like queue
 * does */
static GstFlowReturn drain(GstDxVnpuEnc *self, bool at_eos, bool *stalled_out = nullptr) noexcept
{
    Impl *p = self->impl;
    if (!p->pl)
        return GST_FLOW_OK;
    GstFlowReturn ret = GST_FLOW_OK;
    if (!p->eos_sent) {
        dxvnpu_status_t s = dxvnpu_pipeline_put_eos(p->pl);
        if (s) {
            DXVN_ERROR(self, "Cannot drain the encoder", "dxvnpu_pipeline_put_eos", s);
            ret = GST_FLOW_ERROR;
        }
        p->eos_sent = true;
    }
    bool stalled = false, lost = false;
    if (ret == GST_FLOW_OK) {
        GST_DEBUG_OBJECT(self, "drain started eos=%d", at_eos);
        GST_VIDEO_ENCODER_STREAM_UNLOCK(self);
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
        GST_VIDEO_ENCODER_STREAM_LOCK(self);
    }
    if (stalled) {
        GST_ELEMENT_WARNING(self, STREAM, ENCODE, ("DEEPX vnpu encoder did not drain"),
                            ("drain stalled waited=%" G_GINT64_FORMAT "ms", dxvn::kDrainStallMs));
        ret = GST_FLOW_OK;
    }
    if (stalled_out)
        *stalled_out = stalled;
    GST_DEBUG_OBJECT(self, "drained flow=%s", gst_flow_get_name(ret));
    if (at_eos && lost)
        GST_ELEMENT_FLOW_ERROR(self, ret);
    destroy_pipeline(self, true);
    if (ret != GST_FLOW_FLUSHING)
        drop_pending(GST_VIDEO_ENCODER(self), 0, true);
    return ret;
}

static gboolean gst_dxvnpuenc_open(GstVideoEncoder *enc) noexcept
{
    auto *self = GST_DXVNPUENC(enc);
    GST_OBJECT_LOCK(self);
    const gint id = self->impl->device_id;
    GST_OBJECT_UNLOCK(self);
    DXVN_OPEN_CHECK(self, id);
    GST_DEBUG_OBJECT(self, "device check passed");
    return TRUE;
}

static gboolean gst_dxvnpuenc_start(GstVideoEncoder *enc) noexcept
{
    GST_DXVNPUENC(enc)->impl->flushing = false;
    return TRUE;
}

static gboolean gst_dxvnpuenc_stop(GstVideoEncoder *enc) noexcept
{
    auto *self = GST_DXVNPUENC(enc);
    destroy_pipeline(self, false);
    g_clear_pointer(&self->impl->in_state, gst_video_codec_state_unref);
    std::vector<guint8>().swap(self->impl->staging);
    return TRUE;
}

static gboolean gst_dxvnpuenc_set_format(GstVideoEncoder *enc, GstVideoCodecState *state) noexcept
{
    auto *self = GST_DXVNPUENC(enc);
    Impl *p = self->impl;
    GST_DEBUG_OBJECT(self, "caps set caps=%" GST_PTR_FORMAT, state->caps);
    if (p->pl) {
        GST_INFO_OBJECT(self, "stream changed reason='recreating the device pipeline'");
        if (drain(self, false) == GST_FLOW_ERROR)
            return FALSE;
    }
    GST_OBJECT_LOCK(self);
    p->codec = p->codec_prop;
    GST_OBJECT_UNLOCK(self);
    if (p->in_state)
        gst_video_codec_state_unref(p->in_state);
    p->in_state = gst_video_codec_state_ref(state);

    GstCaps *caps = gst_caps_new_simple(
        p->codec == DXVNPU_CODEC_H265 ? "video/x-h265" : "video/x-h264", "stream-format",
        G_TYPE_STRING, "byte-stream", "alignment", G_TYPE_STRING, "au", nullptr);
    GstVideoCodecState *out = gst_video_encoder_set_output_state(enc, caps, state);
    gst_video_codec_state_unref(out);
    if (!gst_video_encoder_negotiate(enc)) {
        GST_WARNING_OBJECT(self, "caps refused codec=%s reason='downstream rejected'",
                           p->codec == DXVNPU_CODEC_H265 ? "h265" : "h264");
        return FALSE;
    }
    const GstClockTime lat =
        gst_util_uint64_scale(GST_SECOND * kDeviceDepth, 1, fps_of(&state->info));
    gst_video_encoder_set_latency(enc, lat, lat);
    return TRUE;
}

/* the encoder silently garbles any layout other than stride = ALIGN16(width) and
 * slice-height = height, so anything else is repacked */
static void frame_layout(Impl *p, const GstVideoFrame *vf, const guint8 **data, gsize *size,
                         dxvnpu_frame_info_t *fi)
{
    const guint w = GST_VIDEO_FRAME_WIDTH(vf), h = GST_VIDEO_FRAME_HEIGHT(vf);
    const gint s0 = GST_VIDEO_FRAME_PLANE_STRIDE(vf, 0), s1 = GST_VIDEO_FRAME_PLANE_STRIDE(vf, 1);
    const auto *y = static_cast<const guint8 *>(GST_VIDEO_FRAME_PLANE_DATA(vf, 0));
    const auto *uv = static_cast<const guint8 *>(GST_VIDEO_FRAME_PLANE_DATA(vf, 1));
    const gsize stride = GST_ROUND_UP_16(w), uv_rows = (h + 1) / 2;
    fi->width = w;
    fi->height = h;
    fi->stride = static_cast<guint32>(stride);
    fi->slice_height = h;
    fi->format = DXVNPU_COLOR_YUV420SP;
    *size = stride * (h + uv_rows);
    if (static_cast<gsize>(s0) == stride && s1 == s0 && uv == y + stride * h) {
        *data = y;
        return;
    }
    const gsize row = (w + 1) & ~1u;
    p->staging.resize(*size);
    guint8 *dst = p->staging.data();
    for (guint r = 0; r < h; r++)
        std::memcpy(dst + r * stride, y + static_cast<gsize>(r) * s0, row);
    for (gsize r = 0; r < uv_rows; r++)
        std::memcpy(dst + (h + r) * stride, uv + r * s1, row);
    *data = dst;
}

/* handle_frame, stream lock released: true once the device alone kept the input waiting
 * kDrainStallMs */
static bool device_stalled(GstDxVnpuEnc *self, dxvn::StallClock &clk) noexcept
{
    Impl *p = self->impl;
    guint64 progress;
    {
        std::lock_guard<dxs::Mutex> lk(p->lock);
        progress = p->progress;
    }
    return clk.expired(!p->pushing, progress);
}

static GstFlowReturn gst_dxvnpuenc_handle_frame(GstVideoEncoder *enc,
                                                GstVideoCodecFrame *frame) noexcept
{
    auto *self = GST_DXVNPUENC(enc);
    Impl *p = self->impl;
    GstFlowReturn ret;
    {
        std::lock_guard<dxs::Mutex> lk(p->lock);
        ret = p->flow;
        p->returned = ret != GST_FLOW_OK;
    }
    if (ret != GST_FLOW_OK || p->flushing) {
        GST_DEBUG_OBJECT(self, "frame refused flow=%s flushing=%d", gst_flow_get_name(ret),
                         p->flushing.load());
        gst_video_codec_frame_unref(frame);
        return ret != GST_FLOW_OK ? ret : GST_FLOW_FLUSHING;
    }
    if (!p->in_state) {
        GST_DEBUG_OBJECT(self, "frame refused reason='caps not negotiated'");
        gst_video_codec_frame_unref(frame);
        return GST_FLOW_NOT_NEGOTIATED;
    }
    if (!p->pl && !create_pipeline(self)) {
        gst_video_codec_frame_unref(frame);
        return GST_FLOW_ERROR;
    }
    if (GST_VIDEO_CODEC_FRAME_IS_FORCE_KEYFRAME(frame) && !p->warned_force_key) {
        GST_FIXME_OBJECT(self, "the device API cannot force key frames");
        p->warned_force_key = true;
    }

    GstVideoFrame vf;
    if (!gst_video_frame_map(&vf, &p->in_state->info, frame->input_buffer, GST_MAP_READ)) {
        const gsize have = gst_buffer_get_size(frame->input_buffer);
        const gsize need = dxs::frame_bytes_needed(&p->in_state->info, frame->input_buffer);
        if (have < need)
            GST_ELEMENT_ERROR(self, STREAM, FORMAT, ("Frame is smaller than its caps describe"),
                              ("frame too small frame=%u bytes=%" G_GSIZE_FORMAT
                               " need=%" G_GSIZE_FORMAT, frame->system_frame_number, have, need));
        else
            GST_ELEMENT_ERROR(self, RESOURCE, READ, ("Cannot map the input frame"),
                              ("input map failed frame=%u", frame->system_frame_number));
        gst_video_codec_frame_unref(frame);
        return GST_FLOW_ERROR;
    }
    const guint8 *data = nullptr;
    gsize size = 0;
    dxvnpu_frame_info_t fi{};
    try {
        frame_layout(p, &vf, &data, &size, &fi);
    } catch (const std::exception &e) {
        gst_video_frame_unmap(&vf);
        GST_ELEMENT_ERROR(self, RESOURCE, NO_SPACE_LEFT, ("Out of memory"),
                          ("staging allocation failed reason='%s'", e.what()));
        gst_video_codec_frame_unref(frame);
        return GST_FLOW_ERROR;
    }
    const guint32 sfn = frame->system_frame_number;
    GST_LOG_OBJECT(self, "frame in frame=%u pts=%" GST_TIME_FORMAT " stride=%u slice-height=%u "
                   "packed=%d", sfn, GST_TIME_ARGS(frame->pts), fi.stride, fi.slice_height,
                   data == p->staging.data());
    dxvnpu_pipeline_t pl = p->pl;

    GST_VIDEO_ENCODER_STREAM_UNLOCK(self);
    dxvn::Buffer in;
    const char *what = "dxvnpu_pipeline_acquire_input_buffer";
    dxvnpu_status_t s;
    dxvn::StallClock clk;
    bool stalled = false;
    while ((s = dxvnpu_pipeline_acquire_input_buffer(pl, in.out(), dxvn::kPollMs)) ==
               DXVNPU_TIMEOUT &&
           !halted(p) && !(stalled = device_stalled(self, clk)))
        ;
    if (!s && (what = "dxvnpu_buffer_set_data"))
        s = dxvnpu_buffer_set_data(in.get(), data, size);
    if (!s && (what = "dxvnpu_buffer_set_frame_info"))
        s = dxvnpu_buffer_set_frame_info(in.get(), &fi);
    if (!s && (what = "dxvnpu_buffer_set_pts"))
        s = dxvnpu_buffer_set_pts(in.get(), sfn);
    if (!s) {
        what = "dxvnpu_pipeline_put_buffer";
        bool warned = false;
        while ((s = dxvnpu_pipeline_put_buffer(pl, in.get(), dxvn::kPollMs)) == DXVNPU_TIMEOUT ||
               dxvn::is_thermal(s)) {
            if (halted(p))
                break;
            if (s == DXVNPU_TIMEOUT && (stalled = device_stalled(self, clk)))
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
    GST_VIDEO_ENCODER_STREAM_LOCK(self);
    gst_video_frame_unmap(&vf);
    gst_video_codec_frame_unref(frame);

    if (p->flushing)
        return GST_FLOW_FLUSHING;
    if (s && halted(p)) {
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
        return GST_FLOW_ERROR;
    }
    if (s) {
        DXVN_ERROR(self, "Cannot feed the encoder", what, s);
        return GST_FLOW_ERROR;
    }
    GST_TRACE_OBJECT(self, "frame queued frame=%u", sfn);
    std::lock_guard<dxs::Mutex> lk(p->lock);
    p->returned = p->flow != GST_FLOW_OK;
    return p->flow;
}

static GstFlowReturn gst_dxvnpuenc_finish(GstVideoEncoder *enc) noexcept
{
    return drain(GST_DXVNPUENC(enc), true);
}

static gboolean gst_dxvnpuenc_flush(GstVideoEncoder *enc) noexcept
{
    auto *self = GST_DXVNPUENC(enc);
    GST_DEBUG_OBJECT(self, "flush");
    destroy_pipeline(self, true);
    self->impl->flushing = false;
    return TRUE;
}

static gboolean gst_dxvnpuenc_sink_event(GstVideoEncoder *enc, GstEvent *ev) noexcept
{
    auto *self = GST_DXVNPUENC(enc);
    if (GST_EVENT_TYPE(ev) == GST_EVENT_FLUSH_START) {
        self->impl->flushing = true;
        wake(self->impl);
    }
    return GST_VIDEO_ENCODER_CLASS(gst_dxvnpuenc_parent_class)->sink_event(enc, ev);
}

/* GstVideoEncoder forwards DRAIN at once. Every accepted frame goes out first; a flush, stop,
 * stall or failed push ends the wait and the query returns FALSE */
static gboolean gst_dxvnpuenc_sink_query(GstVideoEncoder *enc, GstQuery *q) noexcept
{
    auto *self = GST_DXVNPUENC(enc);
    if (GST_QUERY_TYPE(q) == GST_QUERY_DRAIN) {
        GST_VIDEO_ENCODER_STREAM_LOCK(self);
        bool drained = false, stalled = false;
        /* not after a task error: it stays for handle_frame to return upstream */
        if (!halted(self->impl))
            drained = drain(self, false, &stalled) == GST_FLOW_OK && !stalled;
        GST_VIDEO_ENCODER_STREAM_UNLOCK(self);
        GST_DEBUG_OBJECT(self, "drain query %s", drained ? "drained" : "interrupted");
        if (!drained)
            return FALSE;
    }
    return GST_VIDEO_ENCODER_CLASS(gst_dxvnpuenc_parent_class)->sink_query(enc, q);
}

static GstStateChangeReturn gst_dxvnpuenc_change_state(GstElement *e, GstStateChange t) noexcept
{
    auto *self = GST_DXVNPUENC(e);
    if (t == GST_STATE_CHANGE_PAUSED_TO_READY) {
        self->impl->flushing = true;
        self->impl->stop = true;
        wake(self->impl);
    }
    return GST_ELEMENT_CLASS(gst_dxvnpuenc_parent_class)->change_state(e, t);
}

static void gst_dxvnpuenc_set_property(GObject *obj, guint id, const GValue *v,
                                       GParamSpec *ps) noexcept
{
    Impl *p = GST_DXVNPUENC(obj)->impl;
    GST_OBJECT_LOCK(obj);
    switch (id) {
    case PROP_CODEC:
        p->codec_prop = g_value_get_enum(v);
        break;
    case PROP_BITRATE:
        p->bitrate = g_value_get_uint(v);
        break;
    case PROP_DEVICE_ID:
        p->device_id = g_value_get_int(v);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
    }
    GST_OBJECT_UNLOCK(obj);
}

static void gst_dxvnpuenc_get_property(GObject *obj, guint id, GValue *v, GParamSpec *ps) noexcept
{
    Impl *p = GST_DXVNPUENC(obj)->impl;
    GST_OBJECT_LOCK(obj);
    switch (id) {
    case PROP_CODEC:
        g_value_set_enum(v, p->codec_prop);
        break;
    case PROP_BITRATE:
        g_value_set_uint(v, p->bitrate);
        break;
    case PROP_DEVICE_ID:
        g_value_set_int(v, p->device_id);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
    }
    GST_OBJECT_UNLOCK(obj);
}

static void gst_dxvnpuenc_finalize(GObject *obj) noexcept
{
    auto *self = GST_DXVNPUENC(obj);
    if (self->impl->pl)
        dxvnpu_pipeline_destroy(&self->impl->pl);
    g_clear_pointer(&self->impl->in_state, gst_video_codec_state_unref);
    delete self->impl;
    G_OBJECT_CLASS(gst_dxvnpuenc_parent_class)->finalize(obj);
}

static void gst_dxvnpuenc_class_init(GstDxVnpuEncClass *klass)
{
    GObjectClass *oc = G_OBJECT_CLASS(klass);
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GstVideoEncoderClass *vc = GST_VIDEO_ENCODER_CLASS(klass);
    const auto flags = static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                                GST_PARAM_MUTABLE_READY);

    GST_DEBUG_CATEGORY_INIT(dxvnpuenc_debug, "dxvnpuenc", 0, "DX-Stream vnpu video encoder");
    dxvn_debug_category();
    oc->set_property = gst_dxvnpuenc_set_property;
    oc->get_property = gst_dxvnpuenc_get_property;
    oc->finalize = gst_dxvnpuenc_finalize;
    g_object_class_install_property(
        oc, PROP_CODEC,
        g_param_spec_enum("codec", "Codec", "Output codec", GST_TYPE_DXVNPUENC_CODEC,
                          DXVNPU_CODEC_H264, flags));
    g_object_class_install_property(
        oc, PROP_BITRATE,
        g_param_spec_uint("bitrate", "Bitrate", "Target bitrate in kbit/s", 1, 100000,
                          DEFAULT_BITRATE, flags));
    g_object_class_install_property(
        oc, PROP_DEVICE_ID,
        g_param_spec_int("device-id", "Device ID", "DEEPX device index (-1 = automatic)", -1,
                         G_MAXINT8, -1, flags));

    gst_element_class_add_pad_template(
        ec, gst_pad_template_new("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
                                 gst_caps_from_string(SINK_CAPS)));
    gst_element_class_add_pad_template(
        ec, gst_pad_template_new("src", GST_PAD_SRC, GST_PAD_ALWAYS,
                                 gst_caps_from_string(SRC_CAPS)));
    gst_element_class_set_static_metadata(ec, "DEEPX vnpu video encoder",
                                          "Codec/Encoder/Video/Hardware",
                                          "Encodes NV12 to H.264/H.265 on a DEEPX device",
                                          "DEEPX");
    ec->change_state = gst_dxvnpuenc_change_state;

    vc->open = gst_dxvnpuenc_open;
    vc->start = gst_dxvnpuenc_start;
    vc->stop = gst_dxvnpuenc_stop;
    vc->set_format = gst_dxvnpuenc_set_format;
    vc->handle_frame = gst_dxvnpuenc_handle_frame;
    vc->finish = gst_dxvnpuenc_finish;
    vc->flush = gst_dxvnpuenc_flush;
    vc->sink_event = gst_dxvnpuenc_sink_event;
    vc->sink_query = gst_dxvnpuenc_sink_query;
}

static void gst_dxvnpuenc_init(GstDxVnpuEnc *self)
{
    self->impl = new Impl;
}
