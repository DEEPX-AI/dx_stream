/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#include "gles_transform_kernel.hpp"
#include "../../general/dxcommon.hpp"

DX_CUSTOM_EXPORT dxt::IVideoTransformKernel* dx_create_gles_transform_kernel() {
    return new dxt::GlesTransformKernel();
}
