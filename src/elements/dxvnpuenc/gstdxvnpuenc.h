#pragma once
#include <gst/gst.h>
#include <gst/video/gstvideoencoder.h>

G_BEGIN_DECLS

G_DECLARE_FINAL_TYPE(GstDxVnpuEnc, gst_dxvnpuenc, GST, DXVNPUENC, GstVideoEncoder)

G_END_DECLS
