#include "dxs_frame_check.h"
#include "dxs_vnpu_memory.h"

namespace dxs {

bool frame_check_info(const GstCaps *caps, GstVideoInfo *vi) noexcept
{
    if (!caps || gst_caps_get_size(caps) != 1)
        return false;
    GstCapsFeatures *f = gst_caps_get_features(caps, 0);
    if (f && !gst_caps_features_is_equal(f, GST_CAPS_FEATURES_MEMORY_SYSTEM_MEMORY) &&
        !dxs_vnpu_caps_has_feature(caps, 0))
        return false;
    return gst_video_info_from_caps(vi, caps);
}

gsize frame_bytes_needed(const GstVideoInfo *vi, GstBuffer *buf) noexcept
{
    if (!vi || !vi->finfo || GST_VIDEO_FORMAT_INFO_IS_TILED(vi->finfo))
        return 0;
    const GstVideoMeta *m = gst_buffer_get_video_meta(buf);
    if (!m)
        return GST_VIDEO_INFO_SIZE(vi);
    gsize need = 0;
    for (guint i = 0; i < m->n_planes; i++)
        need = MAX(need, m->offset[i] + 1);
    return need;
}

} // namespace dxs
