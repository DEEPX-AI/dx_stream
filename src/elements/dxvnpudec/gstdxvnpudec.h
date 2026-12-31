#pragma once
#include <gst/gst.h>
#include <gst/video/gstvideodecoder.h>

G_BEGIN_DECLS

G_DECLARE_FINAL_TYPE(GstDxVnpuDec, gst_dxvnpudec, GST, DXVNPUDEC, GstVideoDecoder)

G_END_DECLS
