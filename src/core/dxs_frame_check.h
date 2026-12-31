#pragma once
#include <gst/video/video.h>

namespace dxs {

/* vi for DXS_CHECK_FRAME_SIZE: false unless caps fix one frame in system or DXVnpu memory, whose
 * buffer sizes are the frame's */
bool frame_check_info(const GstCaps *caps, GstVideoInfo *vi) noexcept;

/* Bytes buf must hold to be mapped as a frame of vi, by the checks gst_video_frame_map makes:
 * the frame size without GstVideoMeta, each plane's start with it. 0 for tiled formats. */
gsize frame_bytes_needed(const GstVideoInfo *vi, GstBuffer *buf) noexcept;

} // namespace dxs

/* For elements that pass frames without mapping them: a buffer too small for a frame of vi gets
 * GST_ELEMENT_WARNING (STREAM/FORMAT) the first time per run (warned: gint *, cleared per run), DEBUG
 * after. The buffer goes on unchanged, as GstVideoFilter lets an unmappable one through. */
#define DXS_CHECK_FRAME_SIZE(el, warned, vi, buf)                                                  \
    G_STMT_START                                                                                   \
    {                                                                                              \
        const gsize dxs_need_ = dxs::frame_bytes_needed((vi), (buf));                              \
        const gsize dxs_have_ = gst_buffer_get_size(buf);                                          \
        if (dxs_have_ < dxs_need_ && g_atomic_int_compare_and_exchange((warned), 0, 1))            \
            GST_ELEMENT_WARNING(el, STREAM, FORMAT, ("Frame is smaller than its caps describe"),   \
                                ("frame too small bytes=%" G_GSIZE_FORMAT " need=%" G_GSIZE_FORMAT \
                                 " format=%s size=%dx%d pts=%" GST_TIME_FORMAT,                    \
                                 dxs_have_, dxs_need_, GST_VIDEO_INFO_NAME(vi),                    \
                                 GST_VIDEO_INFO_WIDTH(vi), GST_VIDEO_INFO_HEIGHT(vi),              \
                                 GST_TIME_ARGS(GST_BUFFER_PTS(buf))));                             \
        else if (dxs_have_ < dxs_need_)                                                            \
            GST_DEBUG_OBJECT(el, "frame too small bytes=%" G_GSIZE_FORMAT " need=%" G_GSIZE_FORMAT \
                             " pts=%" GST_TIME_FORMAT, dxs_have_, dxs_need_,                       \
                             GST_TIME_ARGS(GST_BUFFER_PTS(buf)));                                  \
    }                                                                                              \
    G_STMT_END
