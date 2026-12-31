#pragma once
#include <gst/gst.h>
#include <dxvnpu/dxvnpu_c_api.h>

/* keeps a decoder pipeline alive while frames it produced are still referenced downstream */
struct DxvnPipelineOwner;
DxvnPipelineOwner *dxvn_owner_new(dxvnpu_pipeline_t pl) noexcept;
/* device frames still alive downstream; the caller holds its own reference */
guint dxvn_owner_frames(DxvnPipelineOwner *o) noexcept;
/* destroys the pipeline once the last frame is gone */
void dxvn_owner_unref(DxvnPipelineOwner *o) noexcept;

/* wraps a decoded device frame without copying; the memory owns the handle and an owner ref.
 * relays: device references the handle holds, one per inference pipeline it may feed */
GstMemory *dxvn_memory_wrap(dxvnpu_buffer_t handle, const dxvnpu_frame_info_t &fi,
                            gint32 device, DxvnPipelineOwner *owner, guint relays) noexcept;
