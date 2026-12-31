#pragma once
#include <gst/video/video.h>

/* Frame -> JPEG (GStreamer jpegenc) -> base64. g_free() the result; NULL and *err on failure */
gchar *dxs_jpeg_encode_b64(GstBuffer *buf, const GstVideoInfo *info, GError **err);
