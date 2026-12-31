/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#pragma once
#include <cmath>
#include <vector>
#include "canvas.h"

namespace dxosd {

struct Point {
    int x, y;
};

/* Rectangles are half-open: [x0, x1) x [y0, y1). */
void fill_rect(Canvas &c, int x0, int y0, int x1, int y1, const Color &col) noexcept;
/* Outline drawn inside the rectangle, t pixels wide. */
void rect(Canvas &c, int x0, int y0, int x1, int y1, int t, const Color &col) noexcept;
void line(Canvas &c, Point a, Point b, int t, const Color &col) noexcept;
void circle(Canvas &c, Point center, int r, const Color &col) noexcept;
void polygon(Canvas &c, const Point *pts, int n, int t, const Color &col) noexcept;

/* 8x8 ASCII bitmap font scaled by an integer factor; non-ASCII bytes print as '?'. */
constexpr int kGlyph = 8;
int text_width(const char *s, int scale) noexcept;
/* (x, y) is the top-left corner of the first glyph. */
void text(Canvas &c, int x, int y, const char *s, int scale, const Color &col) noexcept;

/* Nearest-neighbour upscale of an mw x mh map placed on area (frame pixels, clipped to the
 * frame): blends color_of(map index) with alpha a/256; nullptr skips the pixel. */
template <class F>
void blend_map(Canvas &c, float ax0, float ay0, float ax1, float ay1, int mw, int mh, int a,
               F color_of)
{
    if (mw <= 0 || mh <= 0 || !(ax1 > ax0) || !(ay1 > ay0))
        return;
    const int x0 = std::max(0, static_cast<int>(std::floor(ax0)));
    const int y0 = std::max(0, static_cast<int>(std::floor(ay0)));
    const int x1 = std::min(c.width(), static_cast<int>(std::ceil(ax1)));
    const int y1 = std::min(c.height(), static_cast<int>(std::ceil(ay1)));
    if (x0 >= x1 || y0 >= y1)
        return;
    std::vector<int> mx(static_cast<size_t>(x1 - x0)), my(static_cast<size_t>(y1 - y0));
    const float sx = mw / (ax1 - ax0), sy = mh / (ay1 - ay0);
    for (int x = x0; x < x1; x++)
        mx[x - x0] = std::clamp(static_cast<int>(std::floor((x + 0.5f - ax0) * sx)), 0, mw - 1);
    for (int y = y0; y < y1; y++)
        my[y - y0] = std::clamp(static_cast<int>(std::floor((y + 0.5f - ay0) * sy)), 0, mh - 1);
    c.blend(x0, y0, x1, y1, a, [&](int x, int y) {
        return color_of(static_cast<size_t>(my[y - y0]) * mw + mx[x - x0]);
    });
}

} // namespace dxosd
