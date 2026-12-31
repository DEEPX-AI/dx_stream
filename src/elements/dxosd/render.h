/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#pragma once
#include <dxstream/dxs_c_api.h>
#include "canvas.h"

namespace dxosd {

/* Draws everything in the frame Meta onto the canvas. Meta coordinates are pixels of this frame.
 * False on allocation failure. */
bool render_frame(Canvas &c, const dxs_frame_t *f) noexcept;

} // namespace dxosd
