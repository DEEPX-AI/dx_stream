#include "dxs_transform.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include <libyuv.h>

using namespace libyuv;

namespace {

struct Yuv {
    dxs_transform_cfg_t cfg;
    std::unique_ptr<uint8_t[]> scratch;
    size_t scratch_size = 0;
};

} // namespace

static bool is_packed(GstVideoFormat f) noexcept
{
    return f == GST_VIDEO_FORMAT_RGB || f == GST_VIDEO_FORMAT_BGR;
}

static bool yuv_supports(GstVideoFormat src, GstVideoFormat dst) noexcept
{
    return is_packed(dst) &&
           (is_packed(src) || src == GST_VIDEO_FORMAT_I420 || src == GST_VIDEO_FORMAT_NV12);
}

static void *yuv_create(const dxs_transform_cfg_t *cfg) noexcept
{
    if (cfg->width <= 0 || cfg->height <= 0 || !is_packed(cfg->format))
        return nullptr;
    return new Yuv{ *cfg, nullptr, 0 };
}

static void yuv_destroy(void *p) noexcept
{
    delete static_cast<Yuv *>(p);
}

static uint8_t *scratch(Yuv *t, size_t n)
{
    if (t->scratch_size < n) {
        t->scratch.reset(new uint8_t[n]);
        t->scratch_size = n;
    }
    return t->scratch.get();
}

static void fill_bands(const dxs_transform_cfg_t *c, const dxs_recti_t *r, uint8_t *dst, int stride)
{
    for (int y = 0; y < c->height; y++) {
        uint8_t *row = dst + (size_t)y * stride;
        if (y < r->y || y >= r->y + r->h) {
            std::memset(row, c->pad_value, (size_t)c->width * 3);
        } else {
            std::memset(row, c->pad_value, (size_t)r->x * 3);
            std::memset(row + (size_t)(r->x + r->w) * 3, c->pad_value,
                        (size_t)(c->width - r->x - r->w) * 3);
        }
    }
}

/* BT.601 when the matrix is unknown or has no libyuv table; Yvu tables pair with swapped U/V
 * to give memory R,G,B */
static const YuvConstants *yuv_constants(const GstVideoColorimetry *c, bool rgb)
{
    bool full = c->range == GST_VIDEO_COLOR_RANGE_0_255;
    switch (c->matrix) {
    case GST_VIDEO_COLOR_MATRIX_BT709:
        return full ? (rgb ? &kYvuF709Constants : &kYuvF709Constants)
                    : (rgb ? &kYvuH709Constants : &kYuvH709Constants);
    case GST_VIDEO_COLOR_MATRIX_BT2020:
        return full ? (rgb ? &kYvuV2020Constants : &kYuvV2020Constants)
                    : (rgb ? &kYvu2020Constants : &kYuv2020Constants);
    default:
        return full ? (rgb ? &kYvuJPEGConstants : &kYuvJPEGConstants)
                    : (rgb ? &kYvuI601Constants : &kYuvI601Constants);
    }
}

/* convert same-size image s (crop or scaled) into dst; libyuv RAW = memory R,G,B, RGB24 = B,G,R */
static int convert(const dxs_video_image_t *s, int w, int h, GstVideoFormat dfmt, uint8_t *d, int ds)
{
    bool rgb = dfmt == GST_VIDEO_FORMAT_RGB;
    const YuvConstants *k = yuv_constants(&s->colorimetry, rgb);
    switch (s->format) {
    case GST_VIDEO_FORMAT_I420:
        if (rgb)
            return I420ToRGB24Matrix(s->data[0], s->stride[0], s->data[2], s->stride[2],
                                     s->data[1], s->stride[1], d, ds, k, w, h);
        return I420ToRGB24Matrix(s->data[0], s->stride[0], s->data[1], s->stride[1], s->data[2],
                                 s->stride[2], d, ds, k, w, h);
    case GST_VIDEO_FORMAT_NV12:
        return (rgb ? NV21ToRGB24Matrix : NV12ToRGB24Matrix)(s->data[0], s->stride[0], s->data[1],
                                                             s->stride[1], d, ds, k, w, h);
    default:
        if (s->format == dfmt) {
            for (int y = 0; y < h; y++)
                std::memcpy(d + (size_t)y * ds, s->data[0] + (size_t)y * s->stride[0],
                            (size_t)w * 3);
            return 0;
        }
        return RAWToRGB24(s->data[0], s->stride[0], d, ds, w, h);
    }
}

/* libyuv RGBScale filters in ARGB, whose column blend weighs (127 - f, f) / 128 and darkens by
 * ~1% (libyuv bug 607); scaling each channel as a plane keeps levels. swap: RGB <-> BGR */
static int scale_packed(Yuv *t, const uint8_t *s, int ss, int sw, int sh, uint8_t *d, int ds,
                        int dw, int dh, bool swap)
{
    size_t sn = (size_t)sw * sh, dn = (size_t)dw * dh;
    uint8_t *p = scratch(t, 3 * (sn + dn));
    uint8_t *q = p + 3 * sn;
    SplitRGBPlane(s, ss, p, sw, p + sn, sw, p + 2 * sn, sw, sw, sh);
    for (int i = 0; i < 3; i++)
        if (ScalePlane(p + i * sn, sw, sw, sh, q + i * dn, dw, dw, dh, kFilterLinear) != 0)
            return -1;
    MergeRGBPlane(q + (swap ? 2 * dn : 0), dw, q + dn, dw, q + (swap ? 0 : 2 * dn), dw, d, ds, dw,
                  dh);
    return 0;
}

static int yuv_run(void *p, const dxs_video_image_t *src, const dxs_recti_t *crop,
                   uint8_t *dst, int dst_stride, dxs_placement_t *pl) noexcept
{
    Yuv *t = static_cast<Yuv *>(p);
    const dxs_transform_cfg_t *c = &t->cfg;
    bool sub = !is_packed(src->format);
    int cx = 0, cy = 0, cw = src->width, ch = src->height;

    if (!yuv_supports(src->format, c->format))
        return -1;
    if (crop) {
        cx = std::max(crop->x, 0);
        cy = std::max(crop->y, 0);
        cw = crop->w;
        ch = crop->h;
        if (sub) {
            cx &= ~1;
            cy &= ~1;
        }
        if (cx + cw > src->width)
            cw = src->width - cx;
        if (cy + ch > src->height)
            ch = src->height - cy;
    }
    if (cw <= 0 || ch <= 0)
        return -1;

    dxs_video_image_t cr = *src;
    cr.width = cw;
    cr.height = ch;
    if (sub) {
        cr.data[0] = src->data[0] + (size_t)cy * src->stride[0] + cx;
        if (src->format == GST_VIDEO_FORMAT_I420) {
            cr.data[1] = src->data[1] + (size_t)(cy / 2) * src->stride[1] + cx / 2;
            cr.data[2] = src->data[2] + (size_t)(cy / 2) * src->stride[2] + cx / 2;
        } else {
            cr.data[1] = src->data[1] + (size_t)(cy / 2) * src->stride[1] + (cx / 2) * 2;
        }
    } else {
        cr.data[0] = src->data[0] + (size_t)cy * src->stride[0] + (size_t)cx * 3;
    }

    dxs_recti_t r = dxs_letterbox_rect(c->width, c->height, cw, ch, c->keep_ratio);
    if (c->keep_ratio)
        fill_bands(c, &r, dst, dst_stride);
    uint8_t *d = dst + (size_t)r.y * dst_stride + (size_t)r.x * 3;
    int ret = 0;

    if (cw == r.w && ch == r.h) {
        ret = convert(&cr, r.w, r.h, c->format, d, dst_stride);
    } else if (is_packed(src->format)) {
        ret = scale_packed(t, cr.data[0], cr.stride[0], cw, ch, d, dst_stride, r.w, r.h,
                           src->format != c->format);
    } else {
        /* scale in source format, then convert */
        int hw = (r.w + 1) / 2, hh = (r.h + 1) / 2;
        dxs_video_image_t sc = { src->format, r.w, r.h, { nullptr, nullptr, nullptr }, { 0, 0, 0 },
                           src->colorimetry };
        uint8_t *sd[3] = { nullptr, nullptr, nullptr };
        if (src->format == GST_VIDEO_FORMAT_I420) {
            sd[0] = scratch(t, (size_t)r.w * r.h + 2 * (size_t)hw * hh);
            sd[1] = sd[0] + (size_t)r.w * r.h;
            sd[2] = sd[1] + (size_t)hw * hh;
            sc.stride[0] = r.w;
            sc.stride[1] = sc.stride[2] = hw;
            ret = I420Scale(cr.data[0], cr.stride[0], cr.data[1], cr.stride[1], cr.data[2],
                            cr.stride[2], cw, ch, sd[0], sc.stride[0], sd[1], sc.stride[1],
                            sd[2], sc.stride[2], r.w, r.h, kFilterLinear);
        } else {
            sd[0] = scratch(t, (size_t)r.w * r.h + (size_t)hw * 2 * hh);
            sd[1] = sd[0] + (size_t)r.w * r.h;
            sc.stride[0] = r.w;
            sc.stride[1] = hw * 2;
            ret = NV12Scale(cr.data[0], cr.stride[0], cr.data[1], cr.stride[1], cw, ch, sd[0],
                            sc.stride[0], sd[1], sc.stride[1], r.w, r.h, kFilterLinear);
        }
        std::copy(sd, sd + 3, sc.data);
        if (ret == 0)
            ret = convert(&sc, r.w, r.h, c->format, d, dst_stride);
    }
    if (ret == 0 && pl)
        *pl = { { cx, cy, cw, ch }, r };
    return ret ? -1 : 0;
}

const dxs_transform_ops_t dxs_transform_yuv = {
    "yuv", yuv_supports, yuv_create, yuv_run, yuv_destroy,
};
