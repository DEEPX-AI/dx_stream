/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#include "render.h"
#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>
#include "colormap.h"
#include "draw.h"
#include "palette.h"

namespace dxosd {
namespace {

constexpr int kThick = 2;
constexpr int kPointRadius = 3;
constexpr int kAlpha40 = 102; /* 0.4 * 256, v1 addWeighted(0.6, 0.4) */
constexpr int kOpaque = 256;
constexpr float kKeypointMinScore = 0.5f;
constexpr size_t kCocoKeypoints = 17;

Color rgb(const uint8_t c[3])
{
    return make_color(c[0], c[1], c[2]);
}

const Color &palette(uint64_t i)
{
    static const auto table = [] {
        std::array<Color, kPaletteSize> t{};
        for (size_t k = 0; k < kPaletteSize; k++)
            t[k] = rgb(kPalette[k]);
        return t;
    }();
    return table[i % kPaletteSize];
}

const Color *magma()
{
    static const auto table = [] {
        std::array<Color, 256> t{};
        for (size_t k = 0; k < 256; k++)
            t[k] = rgb(kMagma[k]);
        return t;
    }();
    return table.data();
}

/* Float pixel coordinate to int, bounded so drawing loops stay short. */
int px(float v)
{
    if (!(v == v))
        return -65536;
    return static_cast<int>(std::floor(std::clamp(v, -65536.f, 65536.f)));
}

Point pt(float x, float y)
{
    return { px(x), px(y) };
}

/* v1: track_id, else label, else the first color */
const Color &object_color(const dxs_object_t *o)
{
    if (o->track_id != DXS_TRACK_ID_NONE)
        return palette(o->track_id);
    return palette(o->label >= 0 ? static_cast<uint64_t>(o->label) : 0);
}

std::string name_score(const char *name, int32_t label, float score)
{
    char buf[32];
    std::string s = name ? name : std::to_string(label);
    std::snprintf(buf, sizeof(buf), "=%.2f", static_cast<double>(score));
    return s + buf;
}

/* The first attribute of each inference_id as "name=score", joined with " | ". */
template <typename T, typename GetN, typename Get>
std::string attr_text(const T *x, GetN get_n, Get get)
{
    std::string s;
    std::vector<uint32_t> ids;
    const uint32_t n = get_n(x);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t id;
        int32_t label;
        float score;
        const char *name;
        if (!get(x, i, &id, &label, &score, &name) ||
            std::find(ids.begin(), ids.end(), id) != ids.end())
            continue;
        ids.push_back(id);
        if (!s.empty())
            s += " | ";
        s += name_score(name, label, score);
    }
    return s;
}

/* v1: track_id, else "name=conf"; then the attributes */
std::string object_text(const dxs_object_t *o)
{
    std::string s;
    if (o->track_id != DXS_TRACK_ID_NONE)
        s = std::to_string(o->track_id);
    else if (o->label != DXS_LABEL_NONE)
        s = name_score(dxs_object_get_label_name(o), o->label, o->confidence);
    const std::string a = attr_text(o, dxs_object_get_num_attributes, dxs_object_get_attribute);
    if (!s.empty() && !a.empty())
        s += " | ";
    return s + a;
}

int label_scale(const Canvas &c)
{
    return std::max(1, (c.height() + 240) / 480);
}

/* Filled label background whose bottom-left corner is (x, y), white text on it. */
void label(Canvas &c, int x, int y, const std::string &s, const Color &col)
{
    if (s.empty())
        return;
    const int scale = label_scale(c), pad = scale;
    const int th = kGlyph * scale + 2 * pad;
    fill_rect(c, x, y - th, x + text_width(s.c_str(), scale) + 2 * pad, y, col);
    static const Color white = make_color(255, 255, 255);
    text(c, x + pad, y - th + pad, s.c_str(), scale, white);
}

void draw_seg(Canvas &c, const dxs_frame_t *f)
{
    uint32_t w = 0, h = 0;
    dxs_rect_t a{};
    const uint8_t *m = dxs_frame_get_seg_map(f, &w, &h, &a);
    if (!m)
        return;
    std::array<const Color *, 256> lut;
    for (size_t k = 0; k < lut.size(); k++)
        lut[k] = &palette(k);
    blend_map(c, a.x1, a.y1, a.x2, a.y2, static_cast<int>(w), static_cast<int>(h), kAlpha40,
              [&](size_t i) { return lut[m[i]]; });
}

/* D1-a: the colorized depth replaces the frame inside the map area, like v1. */
void draw_depth(Canvas &c, const dxs_frame_t *f)
{
    uint32_t w = 0, h = 0;
    dxs_rect_t a{};
    const float *d = dxs_frame_get_depth_map(f, &w, &h, &a);
    if (!d)
        return;
    const size_t n = static_cast<size_t>(w) * h;
    float lo = INFINITY, hi = -INFINITY;
    for (size_t i = 0; i < n; i++)
        if (std::isfinite(d[i])) {
            lo = std::min(lo, d[i]);
            hi = std::max(hi, d[i]);
        }
    const float k = hi > lo ? 255.f / (hi - lo) : 0.f;
    std::vector<uint8_t> idx(n);
    for (size_t i = 0; i < n; i++)
        idx[i] = std::isfinite(d[i]) ? static_cast<uint8_t>((d[i] - lo) * k + 0.5f) : 0;
    const Color *lut = magma();
    blend_map(c, a.x1, a.y1, a.x2, a.y2, static_cast<int>(w), static_cast<int>(h), kOpaque,
              [&](size_t i) { return &lut[idx[i]]; });
}

void draw_mask(Canvas &c, const dxs_object_t *o)
{
    uint32_t w = 0, h = 0;
    const uint8_t *m = dxs_object_get_mask(o, &w, &h);
    if (!m)
        return;
    const Color &col = object_color(o);
    blend_map(c, o->box.x1, o->box.y1, o->box.x2, o->box.y2, static_cast<int>(w),
              static_cast<int>(h), kAlpha40, [&](size_t i) { return m[i] ? &col : nullptr; });
}

/* Skeleton only for the 17 COCO points; any other count draws the points alone. */
void draw_keypoints(Canvas &c, const dxs_object_t *o)
{
    uint32_t n = 0;
    const dxs_point_t *k = dxs_object_get_keypoints(o, &n);
    if (!k || !n)
        return;
    auto visible = [&](size_t i) { return k[i].score > kKeypointMinScore; };
    const bool coco = n == kCocoKeypoints;
    if (coco)
        for (size_t i = 0; i < kSkeletonSize; i++) {
            const size_t p = kSkeleton[i][0], q = kSkeleton[i][1];
            if (visible(p) && visible(q))
                line(c, pt(k[p].x, k[p].y), pt(k[q].x, k[q].y), kThick, rgb(kLimbColor[i]));
        }
    const Color &own = object_color(o);
    for (size_t i = 0; i < n; i++)
        if (visible(i))
            circle(c, pt(k[i].x, k[i].y), kPointRadius, coco ? rgb(kKeypointColor[i]) : own);
}

/* Rotated box outline, label at the top-most corner. Returns false when there is no OBB. */
bool draw_obb(Canvas &c, const dxs_object_t *o)
{
    float cx, cy, w, h, ang;
    if (!dxs_object_get_obb(o, &cx, &cy, &w, &h, &ang))
        return false;
    /* corner order of cv::RotatedRect::points */
    const float b = std::cos(ang) * 0.5f, a = std::sin(ang) * 0.5f;
    const float x0 = cx - a * h - b * w, y0 = cy + b * h - a * w;
    const float x1 = cx + a * h - b * w, y1 = cy - b * h - a * w;
    const Point p[4] = { pt(x0, y0), pt(x1, y1), pt(2 * cx - x0, 2 * cy - y0),
                         pt(2 * cx - x1, 2 * cy - y1) };
    const Color &col = object_color(o);
    polygon(c, p, 4, kThick, col);
    int top = 0;
    for (int i = 1; i < 4; i++)
        if (p[i].y < p[top].y)
            top = i;
    label(c, p[top].x, p[top].y, object_text(o), col);
    return true;
}

void draw_box(Canvas &c, const dxs_object_t *o)
{
    const dxs_rect_t &b = o->box;
    if (!(b.x2 > b.x1 && b.y2 > b.y1))
        return;
    const Color &col = object_color(o);
    rect(c, px(b.x1), px(b.y1), px(b.x2), px(b.y2), kThick, col);
    label(c, px(b.x1), px(b.y1), object_text(o), col);
}

/* D1-b: frame attributes as "name=score" (label number without a name) in a band at the
 * bottom-left, sized like v1's CLIP text. */
void draw_frame_attributes(Canvas &c, const dxs_frame_t *f)
{
    const std::string s = attr_text(f, dxs_frame_get_num_attributes, dxs_frame_get_attribute);
    if (s.empty())
        return;
    const int w = c.width(), h = c.height();
    const int area_w = static_cast<int>(w * 0.9), area_h = static_cast<int>(h * 0.15);
    const int mx = static_cast<int>(w * 0.05), my = static_cast<int>(h * 0.02);
    int scale = std::max(1, (h + 90) / 180);
    while (scale > 1 && (text_width(s.c_str(), scale) > area_w || kGlyph * scale > area_h - my))
        scale--;
    const int th = kGlyph * scale;
    static const Color band = make_color(113, 129, 39), white = make_color(255, 255, 255);
    fill_rect(c, 0, h - th - 2 * my, text_width(s.c_str(), scale) + 2 * mx, h, band);
    text(c, mx, h - my - th, s.c_str(), scale, white);
}

} // namespace

bool render_frame(Canvas &c, const dxs_frame_t *f) noexcept
try {
    draw_seg(c, f);
    draw_depth(c, f);
    const uint32_t n = dxs_frame_get_num_objects(f);
    for (uint32_t i = 0; i < n; i++) {
        const dxs_object_t *o = dxs_frame_get_object(f, i);
        if (!o)
            continue;
        draw_mask(c, o);
        draw_keypoints(c, o);
        const bool obb = draw_obb(c, o);
        if (!obb)
            draw_box(c, o);
    }
    draw_frame_attributes(c, f);
    return true;
} catch (...) {
    /* allocation failure: the frame is left partly drawn */
    return false;
}

} // namespace dxosd
