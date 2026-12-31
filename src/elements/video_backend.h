#pragma once
#include <gst/video/gstvideofilter.h>

#define DXS_VIDEO_FORMATS "{ NV12, I420, RGB, BGR }"
#define DXS_VIDEO_DMA GST_VIDEO_CAPS_MAKE_WITH_FEATURES("memory:DMABuf", DXS_VIDEO_FORMATS)
#define DXS_VIDEO_OUT                                                                                  \
    GST_VIDEO_CAPS_MAKE(DXS_VIDEO_FORMATS)                                                             \
    "; " DXS_VIDEO_DMA "; " GST_VIDEO_CAPS_MAKE_WITH_FEATURES("memory:DXVnpu", "NV12")
#define DXS_VIDEO_IN DXS_VIDEO_OUT "; " GST_VIDEO_CAPS_MAKE_WITH_FEATURES("memory:DMABuf", "DMA_DRM") \
    "; " GST_VIDEO_CAPS_MAKE("NV12_128C8")

void video_backend_class(GstBaseTransformClass *bc, guint property_id);
bool video_input_info(const GstCaps *caps, GstVideoInfo *info);
void video_backend_init(GstBaseTransform *bt);
GstCaps *video_memory_caps(GstBaseTransform *bt, GstPadDirection dir, GstCaps *caps);
void video_backend_set(GstBaseTransform *bt, const GValue *v);
void video_backend_get(GstBaseTransform *bt, GValue *v);
gboolean video_backend_query(GstBaseTransform *bt, GstPadDirection dir, GstQuery *q);
