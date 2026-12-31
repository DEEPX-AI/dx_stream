/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#pragma once
#include <gst/base/gstbasetransform.h>

/* dxosd: draws the frame Meta (boxes, OBB, keypoints, face, masks, seg, depth, frame class)
 * Caps:    sink = src = video/x-raw {RGB, BGR, I420, NV12} or application/x-dxvideoraw
 * L1:      in place on the CPU (GST_MAP_READWRITE), Meta unchanged, coordinates not scaled
 * L2:      per-stream video info from CAPS / wrapped CAPS (dxs::StreamInfo); with plain
 *          video/x-raw caps the CAPS info is used whatever the Meta stream_id */

G_BEGIN_DECLS

G_DECLARE_FINAL_TYPE(GstDxOsd, gst_dxosd, GST, DXOSD, GstBaseTransform)

G_END_DECLS
