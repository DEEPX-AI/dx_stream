/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#include "draw.h"
#include <cstdlib>
#include <cstring>
#include "font8x8.h"

namespace dxosd {

void fill_rect(Canvas &c, int x0, int y0, int x1, int y1, const Color &col) noexcept
{
    y0 = std::max(y0, 0);
    y1 = std::min(y1, c.height());
    for (int y = y0; y < y1; y++)
        c.hspan(x0, x1, y, col);
}

void rect(Canvas &c, int x0, int y0, int x1, int y1, int t, const Color &col) noexcept
{
    if (x1 <= x0 || y1 <= y0)
        return;
    t = std::max(1, std::min({ t, x1 - x0, y1 - y0 }));
    fill_rect(c, x0, y0, x1, y0 + t, col);
    fill_rect(c, x0, y1 - t, x1, y1, col);
    fill_rect(c, x0, y0 + t, x0 + t, y1 - t, col);
    fill_rect(c, x1 - t, y0 + t, x1, y1 - t, col);
}

void line(Canvas &c, Point a, Point b, int t, const Color &col) noexcept
{
    t = std::max(t, 1);
    const int off = t / 2;
    /* skip lines entirely outside the frame (also bounds the loop for huge coordinates) */
    if (std::max(a.x, b.x) + t < 0 || std::max(a.y, b.y) + t < 0 ||
        std::min(a.x, b.x) - t >= c.width() || std::min(a.y, b.y) - t >= c.height())
        return;
    const int dx = std::abs(b.x - a.x), dy = -std::abs(b.y - a.y);
    const int sx = a.x < b.x ? 1 : -1, sy = a.y < b.y ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        if (t == 1)
            c.put(a.x, a.y, col);
        else
            fill_rect(c, a.x - off, a.y - off, a.x - off + t, a.y - off + t, col);
        if (a.x == b.x && a.y == b.y)
            break;
        const int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            a.x += sx;
        }
        if (e2 <= dx) {
            err += dx;
            a.y += sy;
        }
    }
}

void circle(Canvas &c, Point p, int r, const Color &col) noexcept
{
    for (int dy = -r; dy <= r; dy++) {
        const int dx = static_cast<int>(std::sqrt(static_cast<float>(r * r - dy * dy)));
        c.hspan(p.x - dx, p.x + dx + 1, p.y + dy, col);
    }
}

void polygon(Canvas &c, const Point *pts, int n, int t, const Color &col) noexcept
{
    for (int i = 0; i < n; i++)
        line(c, pts[i], pts[(i + 1) % n], t, col);
}

int text_width(const char *s, int scale) noexcept
{
    return static_cast<int>(std::strlen(s)) * kGlyph * scale;
}

void text(Canvas &c, int x, int y, const char *s, int scale, const Color &col) noexcept
{
    for (; *s && x < c.width(); s++, x += kGlyph * scale) {
        auto ch = static_cast<unsigned char>(*s);
        const uint8_t *g = font8x8_basic[ch < 128 ? ch : '?'];
        for (int gy = 0; gy < kGlyph; gy++)
            for (int gx = 0; gx < kGlyph; gx++) {
                if (!(g[gy] >> gx & 1))
                    continue;
                for (int sy = 0; sy < scale; sy++)
                    for (int sx = 0; sx < scale; sx++)
                        c.put_text(x + gx * scale + sx, y + gy * scale + sy, col);
            }
    }
}

} // namespace dxosd
