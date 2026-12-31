/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#include "canvas.h"

namespace dxosd {

Color make_color(uint8_t r, uint8_t g, uint8_t b) noexcept
{
    const int y = (66 * r + 129 * g + 25 * b + 128) / 256 + 16;
    const int u = (-38 * r - 74 * g + 112 * b + 128) / 256 + 128;
    const int v = (112 * r - 94 * g - 18 * b + 128) / 256 + 128;
    return { r, g, b, static_cast<uint8_t>(std::clamp(y, 16, 235)),
             static_cast<uint8_t>(std::clamp(u, 16, 240)), static_cast<uint8_t>(std::clamp(v, 16, 240)) };
}

Canvas::Canvas(const GstVideoFrame *f) noexcept
{
    switch (GST_VIDEO_FRAME_FORMAT(f)) {
    case GST_VIDEO_FORMAT_RGB:
        kind_ = Kind::Packed;
        break;
    case GST_VIDEO_FORMAT_BGR:
        kind_ = Kind::Packed;
        ri_ = 2;
        bi_ = 0;
        break;
    case GST_VIDEO_FORMAT_I420:
        kind_ = Kind::I420;
        break;
    case GST_VIDEO_FORMAT_NV12:
        kind_ = Kind::NV12;
        break;
    default:
        return;
    }
    w_ = GST_VIDEO_FRAME_WIDTH(f);
    h_ = GST_VIDEO_FRAME_HEIGHT(f);
    for (guint i = 0; i < GST_VIDEO_FRAME_N_PLANES(f) && i < 3; i++) {
        p_[i] = static_cast<uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(f, i));
        s_[i] = GST_VIDEO_FRAME_PLANE_STRIDE(f, i);
    }
    if (is_yuv()) {
        cw_ = GST_VIDEO_FRAME_COMP_WIDTH(f, 1);
        ch_ = GST_VIDEO_FRAME_COMP_HEIGHT(f, 1);
    }
}

void Canvas::put_chroma(int cx, int cy, const Color &c) noexcept
{
    if (kind_ == Kind::I420) {
        p_[1][static_cast<ptrdiff_t>(cy) * s_[1] + cx] = c.u;
        p_[2][static_cast<ptrdiff_t>(cy) * s_[2] + cx] = c.v;
    } else {
        uint8_t *p = p_[1] + static_cast<ptrdiff_t>(cy) * s_[1] + cx * 2;
        p[0] = c.u;
        p[1] = c.v;
    }
}

void Canvas::put(int x, int y, const Color &c) noexcept
{
    if (x < 0 || y < 0 || x >= w_ || y >= h_)
        return;
    uint8_t *row = p_[0] + static_cast<ptrdiff_t>(y) * s_[0];
    if (kind_ == Kind::Packed) {
        row[x * 3 + ri_] = c.r;
        row[x * 3 + 1] = c.g;
        row[x * 3 + bi_] = c.b;
        return;
    }
    row[x] = c.y;
    put_chroma(x / 2, y / 2, c);
}

void Canvas::put_text(int x, int y, const Color &c) noexcept
{
    if (!is_yuv())
        return put(x, y, c);
    if (x >= 0 && y >= 0 && x < w_ && y < h_)
        p_[0][static_cast<ptrdiff_t>(y) * s_[0] + x] = c.y;
}

void Canvas::hspan(int x0, int x1, int y, const Color &c) noexcept
{
    x0 = std::max(x0, 0);
    x1 = std::min(x1, w_);
    if (y < 0 || y >= h_ || x0 >= x1)
        return;
    uint8_t *row = p_[0] + static_cast<ptrdiff_t>(y) * s_[0];
    if (kind_ == Kind::Packed) {
        for (int x = x0; x < x1; x++) {
            row[x * 3 + ri_] = c.r;
            row[x * 3 + 1] = c.g;
            row[x * 3 + bi_] = c.b;
        }
        return;
    }
    std::fill(row + x0, row + x1, c.y);
    for (int cx = x0 / 2; cx <= (x1 - 1) / 2 && cx < cw_; cx++)
        put_chroma(cx, y / 2, c);
}

} // namespace dxosd
