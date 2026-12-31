#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <gst/video/video.h>
#include "dxs_preprocess.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Standard letterbox: where a src_w x src_h rect lands in a model_w x model_h input.
 * keep_ratio: centered, aspect kept (v1 compute_dst_rect); else the whole input. */
static inline dxs_recti_t dxs_letterbox_rect(int model_w, int model_h, int src_w, int src_h,
                                             bool keep_ratio)
{
    dxs_recti_t r = { 0, 0, model_w, model_h };
    if (!keep_ratio || src_w <= 0 || src_h <= 0 || model_w <= 0 || model_h <= 0)
        return r;
    float ratio_dst = (float)model_w / model_h;
    float ratio_src = (float)src_w / src_h;
    if (ratio_src < ratio_dst) {
        r.h = model_h;
        r.w = (int)(r.h * ratio_src);
    } else {
        r.w = model_w;
        r.h = (int)(r.w / ratio_src);
    }
    r.w = r.w > 1 ? r.w : 1;
    r.h = r.h > 1 ? r.h : 1;
    r.x = (model_w - r.w) / 2;
    r.y = (model_h - r.h) / 2;
    return r;
}

typedef struct {
    GstVideoFormat format;
    int width, height;
    const uint8_t *data[3];
    int stride[3];
    GstVideoColorimetry colorimetry; /* YUV src: matrix and range used for RGB output */
} dxs_video_image_t;

typedef struct {
    int width, height;
    GstVideoFormat format; /* dst: RGB or BGR, packed NHWC uint8 */
    bool keep_ratio;
    uint8_t pad_value;
} dxs_transform_cfg_t;

typedef struct {
    const char *name;
    bool (*supports)(GstVideoFormat src, GstVideoFormat dst);
    void *(*create)(const dxs_transform_cfg_t *cfg);
    /* crop NULL: whole frame. pl (optional): src = crop actually read (after
     * alignment/clipping), dst = placed rect in dst. 0 on success */
    int (*run)(void *t, const dxs_video_image_t *src, const dxs_recti_t *crop,
               uint8_t *dst, int dst_stride, dxs_placement_t *pl);
    void (*destroy)(void *t);
} dxs_transform_ops_t;

extern const dxs_transform_ops_t dxs_transform_yuv;

#ifdef __cplusplus
}
#endif
