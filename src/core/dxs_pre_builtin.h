#pragma once
#include <dxstream/dxs_export.h>
#include "dxs_preprocess.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Output color order is an existing tensor ABI and differs from dxs_pix_t. */
static inline uint32_t dxs_pre_color(uint32_t pix)
{
    switch (pix) {
    case DXS_PIX_NV12: return DXS_COLOR_NV12;
    case DXS_PIX_I420: return DXS_COLOR_I420;
    case DXS_PIX_RGB: return DXS_COLOR_RGB;
    case DXS_PIX_BGR: return DXS_COLOR_BGR;
    default: return UINT32_MAX;
    }
}

static inline int dxs_pre_packed(uint32_t color)
{
    return color == DXS_COLOR_RGB || color == DXS_COLOR_BGR;
}

/* Video requests are whole-frame operations without tensor options. */
static inline int dxs_pre_video_cfg(const dxs_pre_cfg_t *cfg)
{
    return cfg->width && cfg->height && !cfg->model && !cfg->secondary &&
           !cfg->crop.w && !cfg->keep_ratio && cfg->color <= DXS_COLOR_I420;
}

/* Validate all output planes before writing any of them. */
static inline int dxs_pre_frame_ok(const dxs_in_buf_t *dst, uint32_t color, uint32_t w, uint32_t h,
                                  uint32_t row_stride)
{
    if (!dst || dst->kind != DXS_OUT_FRAME || !dst->slot)
        return 0;
    const dxs_dst_frame_t *d = (const dxs_dst_frame_t *)dst->slot;
    if (!d->data[0] || dst->data != d->data[0] || d->stride[0] != row_stride ||
        dst->size < (uint64_t)d->stride[0] * h)
        return 0;
    if (dxs_pre_packed(color))
        return d->stride[0] >= (uint64_t)w * 3;
    if (d->stride[0] < w || !d->data[1])
        return 0;
    const uint32_t cw = w / 2 + (w & 1);
    if (color == DXS_COLOR_NV12)
        return d->stride[1] >= (uint64_t)cw * 2;
    return color == DXS_COLOR_I420 && d->stride[1] >= cw && d->data[2] && d->stride[2] >= cw;
}

/* CPU frames -> tensor or mapped video through libyuv. Always available. */
extern const dxs_preprocess_ops_t dxs_pre_libyuv;

/* cfg->library (dxs_preproc.h) on CPU frames -> DXS_IN_ADDR. One user context per
 * create; the library stays open while any context of it lives. */
extern const dxs_preprocess_ops_t dxs_pre_custom;

/* READY: opens cfg->library and checks its entry and ABI version. */
int dxs_pre_custom_check(const dxs_pre_cfg_t *cfg, char msg[DXS_MSG_LEN]) DXS_NOEXCEPT;

/* The rect run reads: crop (NULL: cfg->crop when w > 0, else the whole frame) clipped to
 * the frame, origin rounded down to even when even (subsampled planes). w or h <= 0: empty */
static inline dxs_recti_t dxs_pre_crop(const dxs_src_frame_t *f, const dxs_recti_t *crop,
                                       const dxs_pre_cfg_t *cfg, int even)
{
    dxs_recti_t r = { 0, 0, (int)f->width, (int)f->height };
    const dxs_recti_t *c = crop ? crop : cfg->crop.w > 0 ? &cfg->crop : NULL;
    if (!c)
        return r;
    int x0 = c->x > 0 ? c->x : 0, y0 = c->y > 0 ? c->y : 0;
    int x1 = c->x + c->w < r.w ? c->x + c->w : r.w;
    int y1 = c->y + c->h < r.h ? c->y + c->h : r.h;
    if (c->w <= 0 || c->h <= 0 || x1 <= x0 || y1 <= y0) {
        r.w = r.h = 0;
        return r;
    }
    if (even) {
        x0 &= ~1;
        y0 &= ~1;
    }
    r.x = x0;
    r.y = y0;
    r.w = x1 - x0;
    r.h = y1 - y0;
    return r;
}

#ifdef __cplusplus
}
#endif
