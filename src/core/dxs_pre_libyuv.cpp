#include "dxs_pre_builtin.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <libyuv/scale.h>
#include <libyuv/convert.h>
#include <libyuv/convert_from.h>
#include <libyuv/planar_functions.h>
#include <new>
#include "dxs_infer_ops.h"
#include "dxs_transform.h"

GST_DEBUG_CATEGORY_STATIC(dxs_libyuv_debug);
#define GST_CAT_DEFAULT dxs_libyuv_debug

/* core is linked into several binaries: each one registers on first use */
static void debug_init()
{
    static gsize once;
    if (g_once_init_enter(&once)) {
        GST_DEBUG_CATEGORY_INIT(dxs_libyuv_debug, "dxs-libyuv", 0, "DX-Stream libyuv preprocess");
        g_once_init_leave(&once, 1);
    }
}

namespace {

/* An input the transform cannot write (NCHW, float32, gray, padded pixels) is converted from
 * packed RGB / BGR in scratch. */
struct LibyuvPre {
    void *xf;
    dxs_pre_cfg_t cfg;
    uint32_t kind, dtype;
    dxs_image_input_t im;
    std::unique_ptr<uint8_t[]> scratch; /* null: direct */
};

} // namespace

G_GNUC_PRINTF(3, 4) static int fail(char *msg, int st, const char *fmt, ...)
{
    const int n = std::snprintf(msg, DXS_MSG_LEN, "libyuv: ");
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg + n, DXS_MSG_LEN - n, fmt, ap);
    va_end(ap);
    return st;
}

static GstVideoFormat gst_format(uint32_t pix)
{
    switch (pix) {
    case DXS_PIX_NV12: return GST_VIDEO_FORMAT_NV12;
    case DXS_PIX_I420: return GST_VIDEO_FORMAT_I420;
    case DXS_PIX_RGB: return GST_VIDEO_FORMAT_RGB;
    case DXS_PIX_BGR: return GST_VIDEO_FORMAT_BGR;
    default: return GST_VIDEO_FORMAT_UNKNOWN;
    }
}

static GstVideoColorMatrix gst_matrix(uint32_t m)
{
    switch (m) {
    case DXS_MATRIX_BT709: return GST_VIDEO_COLOR_MATRIX_BT709;
    case DXS_MATRIX_BT2020: return GST_VIDEO_COLOR_MATRIX_BT2020;
    default: return GST_VIDEO_COLOR_MATRIX_BT601;
    }
}

/* the planes run reads: Y, UV / Y, U, V / packed */
static uint32_t planes(uint32_t pix)
{
    return pix == DXS_PIX_I420 ? 3 : pix == DXS_PIX_NV12 ? 2 : 1;
}

static uint32_t min_stride(uint32_t pix, uint32_t plane, uint32_t w)
{
    if (pix == DXS_PIX_RGB || pix == DXS_PIX_BGR)
        return w * 3;
    if (plane == 0)
        return w;
    return pix == DXS_PIX_NV12 ? (w + 1) / 2 * 2 : (w + 1) / 2;
}

static bool direct(uint32_t dtype, const dxs_image_input_t &im)
{
    return dtype == DXS_DTYPE_U8 && !im.nchw && im.c == 3 && im.sx == 3 && im.sc == 1;
}

/* bytes from the first to past the last element */
static uint64_t extent(uint32_t dtype, const dxs_image_input_t &im)
{
    return static_cast<uint64_t>(im.h - 1) * im.sy + static_cast<uint64_t>(im.w - 1) * im.sx +
           static_cast<uint64_t>(im.c - 1) * im.sc + (dtype == DXS_DTYPE_F32 ? 4 : 1);
}

/* conv: the model input needs the converted path (*im, *dtype set) */
static int check_cfg(const dxs_pre_cfg_t *cfg, bool *conv, dxs_image_input_t *im,
                     uint32_t *dtype, char *msg)
{
    *conv = false;
    const dxs_model_info_t *m = static_cast<const dxs_model_info_t *>(cfg->model);
    if (m) {
        if (m->num_inputs != 1 || !dxs_image_input(&m->inputs[0], im))
            return fail(msg, DXS_ERR_FORMAT,
                        "model input is not NHWC / NCHW uint8 / float32 with 1 or 3 channels");
        *dtype = m->inputs[0].dtype;
        if (!direct(*dtype, *im)) {
            if (im->w != cfg->width || im->h != cfg->height)
                return fail(msg, DXS_ERR_FORMAT, "model input %ux%u, configured %ux%u", im->w,
                            im->h, cfg->width, cfg->height);
            if (m->inputs[0].storage < extent(*dtype, *im))
                return fail(msg, DXS_ERR_FORMAT, "model input size too small");
            *conv = true;
            return DXS_OK;
        }
    }
    if (!cfg->width || !cfg->height || cfg->row_stride < cfg->width * 3)
        return fail(msg, DXS_ERR_FORMAT, "model input %ux%u row stride %u is not packed 3 channels",
                    cfg->width, cfg->height, cfg->row_stride);
    if (cfg->size && cfg->size < static_cast<uint64_t>(cfg->height - 1) * cfg->row_stride +
                                     cfg->width * 3)
        return fail(msg, DXS_ERR_FORMAT, "model input size too small");
    return DXS_OK;
}

static int check(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind, char *msg)
{
    if (f->mem != DXS_MEM_CPU)
        return fail(msg, DXS_ERR_FORMAT, "reads system memory frames only");
    if (gst_format(f->format) == GST_VIDEO_FORMAT_UNKNOWN)
        return fail(msg, DXS_ERR_FORMAT, "unsupported pixel format %u", f->format);
    if (kind == DXS_OUT_FRAME && !dxs_pre_video_cfg(cfg))
        return fail(msg, DXS_ERR_FORMAT, "invalid video configuration");
    if (kind == DXS_OUT_FRAME && !dxs_pre_packed(cfg->color)) {
        if (cfg->color != dxs_pre_color(f->format) &&
            ((f->width && cfg->width != f->width) || (f->height && cfg->height != f->height)))
            return fail(msg, DXS_ERR_FORMAT, "unsupported planar conversion");
    } else {
        if (kind != DXS_IN_ADDR && kind != DXS_OUT_FRAME)
            return fail(msg, DXS_ERR_FORMAT, "unsupported output kind %u", kind);
        bool conv;
        dxs_image_input_t im;
        uint32_t dtype;
        if (int st = check_cfg(cfg, &conv, &im, &dtype, msg))
            return st;
    }
    if (!f->data[0])
        return DXS_OK;
    for (uint32_t i = 0; i < planes(f->format); i++)
        if (!f->data[i] || f->stride[i] < min_stride(f->format, i, f->width))
            return fail(msg, DXS_ERR_FORMAT, "plane %u stride %u too small", i, f->stride[i]);
    return DXS_OK;
}

static int libyuv_probe(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                        char msg[DXS_MSG_LEN]) noexcept
{
    debug_init();
    const int st = check(f, cfg, kind, msg);
    GST_DEBUG_OBJECT(cfg->log, "probe kind=%u %ux%u format=%u mem=%u: %s", kind, f->width,
                     f->height, f->format, f->mem, st ? msg : "taken");
    return st;
}

static int libyuv_create(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                         dxs_pre_t **out, dxs_path_spec_t *spec, char msg[DXS_MSG_LEN]) noexcept
{
    (void)spec;
    *out = nullptr;
    debug_init();
    int st = check(f, cfg, kind, msg);
    if (st)
        return st;
    LibyuvPre *p = new (std::nothrow) LibyuvPre{ nullptr, *cfg, kind, 0, {}, nullptr };
    if (p && kind == DXS_OUT_FRAME && !dxs_pre_packed(cfg->color)) {
        if (cfg->color == DXS_COLOR_NV12 && f->format >= DXS_PIX_RGB) {
            size_t n = static_cast<size_t>((cfg->width + 1) / 2) * ((cfg->height + 1) / 2);
            p->scratch.reset(new (std::nothrow) uint8_t[2 * n]);
            if (!p->scratch) {
                delete p;
                return fail(msg, DXS_ERR_NO_MEMORY, "chroma staging allocation failed");
            }
        }
        *out = reinterpret_cast<dxs_pre_t *>(p);
        return DXS_OK;
    }
    bool conv = false;
    if (p)
        check_cfg(cfg, &conv, &p->im, &p->dtype, msg);
    const bool gray = conv && p->im.c == 1; /* luma wants RGB order */
    dxs_transform_cfg_t tc = { static_cast<int>(cfg->width), static_cast<int>(cfg->height),
                               cfg->color == DXS_COLOR_BGR && !gray ? GST_VIDEO_FORMAT_BGR
                                                                    : GST_VIDEO_FORMAT_RGB,
                               cfg->keep_ratio != 0, static_cast<uint8_t>(cfg->pad_value) };
    if (p && conv)
        p->scratch.reset(new (std::nothrow) uint8_t[static_cast<size_t>(cfg->width) *
                                                    cfg->height * 3]);
    if (!p || (conv && !p->scratch) || !(p->xf = dxs_transform_yuv.create(&tc))) {
        delete p;
        return fail(msg, DXS_ERR_NO_MEMORY, "create failed");
    }
    GST_DEBUG_OBJECT(cfg->log, "create %ux%u format=%u to %ux%u %s", f->width, f->height,
                     f->format, cfg->width, cfg->height, conv ? "converted" : "direct");
    *out = reinterpret_cast<dxs_pre_t *>(p);
    return DXS_OK;
}

/* packed RGB / BGR scratch -> the model input: gray is BT.601 luma in 14-bit fixed point
 * (OpenCV RGB2GRAY), float32 is (v - mean) / std */
static void convert(const LibyuvPre *p, uint8_t *dst)
{
    const dxs_image_input_t &im = p->im;
    const bool f32 = p->dtype == DXS_DTYPE_F32;
    const uint8_t *s = p->scratch.get();
    for (uint32_t y = 0; y < im.h; y++) {
        for (uint32_t x = 0; x < im.w; x++, s += 3) {
            uint8_t luma;
            const uint8_t *v = s;
            if (im.c == 1) {
                luma = static_cast<uint8_t>((4899 * s[0] + 9617 * s[1] + 1868 * s[2] + 8192) >> 14);
                v = &luma;
            }
            uint8_t *o = dst + static_cast<size_t>(y) * im.sy + static_cast<size_t>(x) * im.sx;
            for (uint32_t k = 0; k < im.c; k++, o += im.sc) {
                if (!f32) {
                    *o = v[k];
                    continue;
                }
                const float f = (static_cast<float>(v[k]) - p->cfg.mean[k]) / p->cfg.std[k];
                std::memcpy(o, &f, sizeof f);
            }
        }
    }
}

static int planar(LibyuvPre *p, const dxs_src_frame_t *f, dxs_dst_frame_t *d)
{
    const int w = f->width, h = f->height, ow = p->cfg.width, oh = p->cfg.height;
    const bool nv = p->cfg.color == DXS_COLOR_NV12;
    const auto *a = f->data;
    const auto *b = d->data;
    const auto *s = f->stride;
    const auto *t = d->stride;
    if (f->format == DXS_PIX_NV12) {
        if (nv)
            return libyuv::NV12Scale(a[0], s[0], a[1], s[1], w, h, b[0], t[0], b[1], t[1],
                                     ow, oh, libyuv::kFilterBilinear);
        return libyuv::NV12ToI420(a[0], s[0], a[1], s[1], b[0], t[0], b[1], t[1],
                                  b[2], t[2], w, h);
    }
    if (f->format == DXS_PIX_I420) {
        if (nv)
            return libyuv::I420ToNV12(a[0], s[0], a[1], s[1], a[2], s[2], b[0], t[0],
                                      b[1], t[1], w, h);
        return libyuv::I420Scale(a[0], s[0], a[1], s[1], a[2], s[2], w, h,
                                 b[0], t[0], b[1], t[1], b[2], t[2], ow, oh, libyuv::kFilterBilinear);
    }
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    auto convert = f->format == DXS_PIX_RGB ? libyuv::RAWToI420 : libyuv::RGB24ToI420;
    uint8_t *u = nv ? p->scratch.get() : b[1];
    uint8_t *v = nv ? u + static_cast<size_t>(cw) * ch : b[2];
    int st = convert(a[0], s[0], b[0], t[0], u, nv ? cw : t[1], v, nv ? cw : t[2], w, h);
    if (!st && nv)
        libyuv::MergeUVPlane(u, cw, v, cw, b[1], t[1], cw, ch);
    return st;
}

static int libyuv_run(dxs_pre_t *pre, const dxs_src_frame_t *f, const dxs_recti_t *crop,
                      const dxs_pre_target_t *target, const dxs_in_buf_t *dst,
                      dxs_placement_t *pl, char msg[DXS_MSG_LEN]) noexcept
{
    (void)target;
    LibyuvPre *p = reinterpret_cast<LibyuvPre *>(pre);
    const dxs_pre_cfg_t *c = &p->cfg;
    GstVideoFormat fmt = gst_format(f->format);
    if (f->mem != DXS_MEM_CPU || fmt == GST_VIDEO_FORMAT_UNKNOWN || !f->data[0])
        return fail(msg, DXS_ERR_INVALID, "frame is not a mapped CPU frame");
    if (!dst || dst->kind != p->kind)
        return fail(msg, DXS_ERR_INVALID, "destination differs from configured path");
    if (p->kind == DXS_OUT_FRAME &&
        (crop || !dxs_pre_frame_ok(dst, c->color, c->width, c->height, c->row_stride)))
        return fail(msg, DXS_ERR_INVALID, "invalid video destination or crop");
    if (!p->xf) {
        if (dst->kind != DXS_OUT_FRAME || planar(p, f, static_cast<dxs_dst_frame_t *>(dst->slot)))
            return fail(msg, DXS_ERR_FAILED, "planar transform failed");
        if (pl)
            *pl = {{0, 0, int(f->width), int(f->height)}, {0, 0, int(c->width), int(c->height)}};
        return DXS_OK;
    }
    const uint64_t need = p->scratch ? extent(p->dtype, p->im)
                                     : static_cast<uint64_t>(c->height - 1) * c->row_stride +
                                           c->width * 3;
    if (!dst->data || (dst->size && dst->size < need))
        return fail(msg, DXS_ERR_INVALID, "input buffer missing or smaller than the model input");
    bool sub = fmt == GST_VIDEO_FORMAT_NV12 || fmt == GST_VIDEO_FORMAT_I420;
    dxs_recti_t r = dxs_pre_crop(f, crop, c, sub);
    if (r.w <= 0 || r.h <= 0)
        return fail(msg, DXS_ERR_FORMAT, "empty crop");

    dxs_video_image_t img = {};
    img.format = fmt;
    img.width = static_cast<int>(f->width);
    img.height = static_cast<int>(f->height);
    for (uint32_t i = 0; i < planes(f->format); i++) {
        img.data[i] = f->data[i];
        img.stride[i] = static_cast<int>(f->stride[i]);
    }
    img.colorimetry.range = f->full_range ? GST_VIDEO_COLOR_RANGE_0_255
                                          : GST_VIDEO_COLOR_RANGE_16_235;
    img.colorimetry.matrix = gst_matrix(f->matrix);
    GST_TRACE_OBJECT(c->log, "run %ux%u crop %d,%d %dx%d", f->width, f->height, r.x, r.y, r.w,
                     r.h);
    dxs_placement_t got;
    uint8_t *out = p->scratch ? p->scratch.get() : static_cast<uint8_t *>(dst->data);
    const uint32_t row = p->scratch ? c->width * 3 : c->row_stride;
    if (dxs_transform_yuv.run(p->xf, &img, &r, out, static_cast<int>(row), &got) != 0)
        return fail(msg, DXS_ERR_FAILED, "transform failed for a %dx%d crop", r.w, r.h);
    if (p->scratch)
        convert(p, static_cast<uint8_t *>(dst->data));
    if (pl)
        *pl = got;
    return DXS_OK;
}

static void libyuv_destroy(dxs_pre_t *pre) noexcept
{
    LibyuvPre *p = reinterpret_cast<LibyuvPre *>(pre);
    if (!p)
        return;
    GST_DEBUG_OBJECT(p->cfg.log, "destroy");
    dxs_transform_yuv.destroy(p->xf);
    delete p;
}

const dxs_preprocess_ops_t dxs_pre_libyuv = {
    "libyuv",           DXS_MEM_BIT(DXS_MEM_CPU), DXS_IN_BIT(DXS_IN_ADDR) | DXS_IN_BIT(DXS_OUT_FRAME), nullptr,
    libyuv_probe,       libyuv_create,            libyuv_run,              libyuv_destroy,
};
