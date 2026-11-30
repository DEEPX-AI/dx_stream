/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#ifndef GST_DXSCALE_H
#define GST_DXSCALE_H

#include "dxcommon.hpp"
#include "transforms/transform_kernel_pool.hpp"
#include <gst/base/gstbasetransform.h>
#include <gst/gst.h>
#include <gst/video/video.h>

G_BEGIN_DECLS

#define GST_TYPE_DXSCALE (gst_dxscale_get_type())
G_DECLARE_FINAL_TYPE(GstDxScale, gst_dxscale, GST, DXSCALE, GstBaseTransform)

struct _GstDxScale {
    GstBaseTransform _parent_instance;

    GstVideoInfo _input_info;
    GstVideoInfo _output_info;

    std::unique_ptr<dxt::TransformKernelPool> _kernel_pool;

    guint _width;
    guint _height;

    gboolean _negotiated;
};

G_END_DECLS

#endif // GST_DXSCALE_H
