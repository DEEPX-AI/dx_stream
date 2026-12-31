#pragma once
#include <gst/gst.h>

/* vnpu driver device nodes; the codec rank follows them */
#define DXS_VNPU_DEV_DIR "/dev"
#define DXS_VNPU_DEV_PREFIX "pcie-vnpu-"

/* Registers dxvnpudec and dxvnpuenc into the core plugin (vnpu module's elements hook). */
gboolean dxs_vnpu_codec_register(GstPlugin *plugin) noexcept;
