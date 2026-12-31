/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <gst/video/video.h>

namespace dxosd {

/* RGB plus its BT.601 studio-range Y/U/V */
struct Color {
    uint8_t r, g, b;
    uint8_t y, u, v;
};

Color make_color(uint8_t r, uint8_t g, uint8_t b) noexcept;

/* Pixel writer over a mapped RGB, BGR, I420 or NV12 frame. All writes are clipped to the frame. */
class Canvas {
public:
    /* frame must stay mapped while the canvas is used */
    explicit Canvas(const GstVideoFrame *frame) noexcept;

    bool valid() const noexcept { return kind_ != Kind::None; }
    bool is_yuv() const noexcept { return kind_ == Kind::I420 || kind_ == Kind::NV12; }
    int width() const noexcept { return w_; }
    int height() const noexcept { return h_; }

    void put(int x, int y, const Color &c) noexcept;
    /* Text pixel: full color on packed frames, Y only on YUV frames (D5). */
    void put_text(int x, int y, const Color &c) noexcept;
    /* Fills [x0, x1) on row y. */
    void hspan(int x0, int x1, int y, const Color &c) noexcept;

    /* Blends color_at(x, y) (nullptr = skip) over [x0, x1) x [y0, y1) with alpha a/256.
     * On YUV frames each chroma sample takes the color of its top-left luma pixel. */
    template <class F> void blend(int x0, int y0, int x1, int y1, int a, F color_at) noexcept;

private:
    enum class Kind { None, Packed, I420, NV12 };

    static uint8_t mix(uint8_t d, uint8_t s, int a) noexcept
    {
        return static_cast<uint8_t>((d * (256 - a) + s * a + 128) >> 8);
    }
    void put_chroma(int cx, int cy, const Color &c) noexcept;

    Kind kind_ = Kind::None;
    int w_ = 0, h_ = 0, cw_ = 0, ch_ = 0;
    uint8_t *p_[3] = {};
    int s_[3] = {};
    int ri_ = 0, bi_ = 2; /* packed channel offsets of R and B */
};

template <class F> void Canvas::blend(int x0, int y0, int x1, int y1, int a, F color_at) noexcept
{
    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);
    x1 = std::min(x1, w_);
    y1 = std::min(y1, h_);
    if (x0 >= x1 || y0 >= y1)
        return;
    /* locals: pixel writes through uint8_t * would otherwise reload the members per pixel */
    uint8_t *const base = p_[0];
    const ptrdiff_t stride = s_[0];
    const int ri = ri_, bi = bi_;
    const bool packed = kind_ == Kind::Packed;
    for (int y = y0; y < y1; y++) {
        uint8_t *row = base + static_cast<ptrdiff_t>(y) * stride;
        if (packed) {
            for (int x = x0; x < x1; x++) {
                const Color *c = color_at(x, y);
                if (!c)
                    continue;
                uint8_t *p = row + x * 3;
                p[ri] = mix(p[ri], c->r, a);
                p[1] = mix(p[1], c->g, a);
                p[bi] = mix(p[bi], c->b, a);
            }
        } else {
            for (int x = x0; x < x1; x++) {
                const Color *c = color_at(x, y);
                if (c)
                    row[x] = mix(row[x], c->y, a);
            }
        }
    }
    if (!is_yuv())
        return;
    const bool i420 = kind_ == Kind::I420;
    uint8_t *const up = p_[1], *const vp = p_[2];
    const ptrdiff_t us = s_[1], vs = s_[2];
    const int cy1 = std::min((y1 + 1) / 2, ch_), cx1 = std::min((x1 + 1) / 2, cw_);
    for (int cy = y0 / 2; cy < cy1; cy++) {
        uint8_t *u = up + cy * us, *v = i420 ? vp + cy * vs : u + 1;
        const int step = i420 ? 1 : 2;
        for (int cx = x0 / 2; cx < cx1; cx++) {
            const Color *c = color_at(std::max(cx * 2, x0), std::max(cy * 2, y0));
            if (!c)
                continue;
            const ptrdiff_t o = static_cast<ptrdiff_t>(cx) * step;
            u[o] = mix(u[o], c->u, a);
            v[o] = mix(v[o], c->v, a);
        }
    }
}

} // namespace dxosd
