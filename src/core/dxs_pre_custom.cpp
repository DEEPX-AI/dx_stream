#include "dxs_pre_builtin.h"
#include <gmodule.h>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <new>
#include <vector>
#include <dxstream/dxs_preproc.h>
#include "dxs_infer_ops.h"
#include "dxs_transform.h"

static_assert(DXS_MAX_RANK == DXS_TENSOR_MAX_RANK, "rank");

GST_DEBUG_CATEGORY_STATIC(dxs_custompre_debug);
#define GST_CAT_DEFAULT dxs_custompre_debug

/* core is linked into several binaries: each one registers on first use */
static void debug_init()
{
    static gsize once;
    if (g_once_init_enter(&once)) {
        GST_DEBUG_CATEGORY_INIT(dxs_custompre_debug, "dxs-custompre", 0, "DX-Stream custom preprocess library");
        g_once_init_leave(&once, 1);
    }
}

namespace {

struct CustomPre {
    GModule *mod = nullptr;
    dxs_preproc_t pp{};
    void *ctx = nullptr;
    dxs_pre_cfg_t cfg{};
    std::vector<dxs_tensor_view_t> outs;
    dxs_tensor_view_t in{};
};

} // namespace

G_GNUC_PRINTF(3, 4) static int fail(char *msg, int st, const char *fmt, ...)
{
    const int n = std::snprintf(msg, DXS_MSG_LEN, "custom preprocess: ");
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg + n, DXS_MSG_LEN - n, fmt, ap);
    va_end(ap);
    return st;
}

/* 4.0.0 layout; fields are only appended after last_error */
static constexpr size_t kPreprocMin = offsetof(dxs_preproc_t, last_error) + sizeof(void *);

/* GModule refcounts per path: the library is unloaded when its last user closes it.
 * *pp: the .so's table in this host's layout, fields it does not know zeroed */
static int open_lib(const char *path, GModule **mod, dxs_preproc_t *pp, char *msg)
{
    *mod = nullptr;
    if (!path || !*path)
        return fail(msg, DXS_ERR_INVALID, "no library set");
    GModule *m = g_module_open(path, G_MODULE_BIND_LOCAL);
    if (!m)
        return fail(msg, DXS_ERR_NOT_FOUND, "cannot open %s: %s", path, g_module_error());
    gpointer sym = nullptr;
    const dxs_preproc_t *p = nullptr;
    int st = DXS_OK;
    if (!g_module_symbol(m, "dxs_preproc_entry", &sym) || !sym)
        st = fail(msg, DXS_ERR_INVALID,
                  "%s has no dxs_preproc_entry; rebuild it against dxs_preproc.h", path);
    else if (!(p = reinterpret_cast<dxs_preproc_entry_fn>(sym)()) ||
             p->struct_size < kPreprocMin || p->struct_size > sizeof(dxs_preproc_t))
        st = fail(msg, DXS_ERR_INVALID,
                  "%s: invalid dxs_preproc_t: struct_size %u, expected %zu (oldest accepted "
                  "%zu); rebuild it against dxs_preproc.h", path, p ? p->struct_size : 0u,
                  sizeof(dxs_preproc_t), kPreprocMin);
    if (!st) {
        *pp = dxs_preproc_t{};
        std::memcpy(pp, p, p->struct_size);
        pp->struct_size = sizeof *pp;
        if (!pp->create || !pp->process || !pp->destroy || !pp->last_error)
            st = fail(msg, DXS_ERR_INVALID, "%s: dxs_preproc_t has NULL callbacks", path);
    }
    if (st) {
        g_module_close(m);
        return st;
    }
    *mod = m;
    return DXS_OK;
}

int dxs_pre_custom_check(const dxs_pre_cfg_t *cfg, char msg[DXS_MSG_LEN]) noexcept
{
    GModule *mod;
    dxs_preproc_t pp;
    int st = open_lib(cfg->library, &mod, &pp, msg);
    if (!st)
        g_module_close(mod);
    return st;
}

static dxs_tensor_view_t view(const dxs_tensor_desc_t &d)
{
    dxs_tensor_view_t t = {};
    t.name = d.name;
    t.dtype = static_cast<uint32_t>(d.dtype);
    t.rank = d.rank;
    std::memcpy(t.dims, d.dims, sizeof t.dims);
    std::memcpy(t.strides, d.strides, sizeof t.strides);
    return t;
}

static uint32_t fourcc(uint32_t pix)
{
    switch (pix) {
    case DXS_PIX_NV12: return DXS_FOURCC_NV12;
    case DXS_PIX_I420: return DXS_FOURCC_I420;
    case DXS_PIX_RGB: return DXS_FOURCC_RGB;
    case DXS_PIX_BGR: return DXS_FOURCC_BGR;
    default: return 0;
    }
}

static int check(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind, char *msg)
{
    if (!cfg->library)
        return fail(msg, DXS_ERR_FORMAT, "no library set");
    if (f->mem != DXS_MEM_CPU)
        return fail(msg, DXS_ERR_FORMAT, "reads system memory frames only");
    if (kind != DXS_IN_ADDR)
        return fail(msg, DXS_ERR_FORMAT, "writes input kind ADDR only, not %u", kind);
    if (!fourcc(f->format))
        return fail(msg, DXS_ERR_FORMAT, "unsupported pixel format %u", f->format);
    return DXS_OK;
}

static int custom_probe(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                        char msg[DXS_MSG_LEN]) noexcept
{
    debug_init();
    const int st = check(f, cfg, kind, msg);
    GST_DEBUG_OBJECT(cfg->log, "probe kind=%u %ux%u format=%u mem=%u: %s", kind, f->width,
                     f->height, f->format, f->mem, st ? msg : "taken");
    return st;
}

static void custom_destroy(dxs_pre_t *pre) noexcept
{
    CustomPre *p = reinterpret_cast<CustomPre *>(pre);
    if (!p)
        return;
    GST_DEBUG_OBJECT(p->cfg.log, "destroy");
    if (p->ctx)
        p->pp.destroy(p->ctx);
    if (p->mod)
        g_module_close(p->mod);
    delete p;
}

static int custom_create(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                         dxs_pre_t **out, dxs_path_spec_t *spec, char msg[DXS_MSG_LEN]) noexcept
{
    (void)spec;
    *out = nullptr;
    debug_init();
    int st = check(f, cfg, kind, msg);
    if (st)
        return st;
    CustomPre *p = new (std::nothrow) CustomPre();
    if (!p)
        return fail(msg, DXS_ERR_NO_MEMORY, "out of memory");
    if ((st = open_lib(cfg->library, &p->mod, &p->pp, msg))) {
        delete p;
        return st;
    }
    p->cfg = *cfg;
    dxs_model_view_t mi = {};
    mi.struct_size = sizeof mi;
    mi.in_w = cfg->width;
    mi.in_h = cfg->height;
    const dxs_model_info_t *m = static_cast<const dxs_model_info_t *>(cfg->model);
    try {
        if (m) {
            for (uint32_t k = 0; k < m->num_outputs; k++)
                p->outs.push_back(view(m->outputs[k]));
            mi.n_outputs = m->num_outputs;
            mi.outputs = p->outs.data();
        }
    } catch (...) {
        custom_destroy(reinterpret_cast<dxs_pre_t *>(p));
        return fail(msg, DXS_ERR_NO_MEMORY, "out of memory");
    }
    if (m && m->num_inputs) {
        p->in = view(m->inputs[0]);
    } else {
        p->in.dtype = DXS_DTYPE_U8;
        p->in.rank = 4;
        const uint32_t dims[4] = { 1, cfg->height, cfg->width, 3 };
        const uint32_t strides[4] = { cfg->height * cfg->row_stride, cfg->row_stride, 3, 1 };
        std::memcpy(p->in.dims, dims, sizeof dims);
        std::memcpy(p->in.strides, strides, sizeof strides);
    }
    int r = -1;
    try {
        r = p->pp.create(&mi, cfg->config ? cfg->config : "{}", &p->ctx);
    } catch (...) {
        r = -1;
    }
    if (r != 0) {
        const char *e = p->ctx ? p->pp.last_error(p->ctx) : nullptr;
        st = fail(msg, DXS_ERR_FAILED, "%s: create failed (%d): %s", cfg->library, r,
                  e ? e : "");
        custom_destroy(reinterpret_cast<dxs_pre_t *>(p));
        return st;
    }
    GST_DEBUG_OBJECT(cfg->log, "create library=%s %ux%u format=%u to %ux%u outputs=%u",
                     cfg->library, f->width, f->height, f->format, cfg->width, cfg->height,
                     mi.n_outputs);
    *out = reinterpret_cast<dxs_pre_t *>(p);
    return DXS_OK;
}

static int custom_run(dxs_pre_t *pre, const dxs_src_frame_t *f, const dxs_recti_t *crop,
                      const dxs_pre_target_t *target, const dxs_in_buf_t *dst,
                      dxs_placement_t *pl, char msg[DXS_MSG_LEN]) noexcept
{
    CustomPre *p = reinterpret_cast<CustomPre *>(pre);
    const dxs_pre_cfg_t *c = &p->cfg;
    if (f->mem != DXS_MEM_CPU || !fourcc(f->format) || !f->data[0])
        return fail(msg, DXS_ERR_INVALID, "frame is not a mapped CPU frame");
    if (!dst->data)
        return fail(msg, DXS_ERR_INVALID, "input buffer has no CPU address");
    dxs_recti_t r = dxs_pre_crop(f, crop, c, 0);
    if (r.w <= 0 || r.h <= 0)
        return fail(msg, DXS_ERR_FORMAT, "empty crop");

    dxs_image_t img = {};
    img.struct_size = sizeof img;
    img.fourcc = fourcc(f->format);
    img.w = f->width;
    img.h = f->height;
    img.n_planes = f->format == DXS_PIX_I420 ? 3 : f->format == DXS_PIX_NV12 ? 2 : 1;
    for (uint32_t i = 0; i < img.n_planes && i < DXS_MAX_PLANES; i++) {
        img.data[i] = f->data[i];
        img.stride[i] = f->stride[i];
    }
    dxs_target_t t = {};
    t.struct_size = sizeof t;
    t.rect = dxs_rect_t{ static_cast<float>(r.x), static_cast<float>(r.y),
                         static_cast<float>(r.x + r.w), static_cast<float>(r.y + r.h) };
    if (target) {
        t.obj = static_cast<const dxs_object_view_t *>(target->object);
        t.track_id = target->track_id;
        t.stream_id = target->stream_id;
    }
    GST_TRACE_OBJECT(c->log, "run %ux%u crop %d,%d %dx%d", f->width, f->height, r.x, r.y, r.w,
                     r.h);
    dxs_tensor_view_t meta = p->in;
    meta.data = dst->data;
    int rc = -1;
    try {
        rc = p->pp.process(p->ctx, &img, &t, &meta, dst->data);
    } catch (...) {
        return fail(msg, DXS_ERR_FORMAT, "process threw an exception");
    }
    if (rc != 0) {
        const char *e = p->pp.last_error(p->ctx);
        return fail(msg, DXS_ERR_FORMAT, "process failed (%d): %s", rc, e ? e : "");
    }
    if (pl)
        *pl = dxs_placement_t{ r, dxs_letterbox_rect(static_cast<int>(c->width),
                                                     static_cast<int>(c->height), r.w, r.h,
                                                     c->keep_ratio != 0) };
    return DXS_OK;
}

const dxs_preprocess_ops_t dxs_pre_custom = {
    "custom",          DXS_MEM_BIT(DXS_MEM_CPU), DXS_IN_BIT(DXS_IN_ADDR), nullptr,
    custom_probe,      custom_create,            custom_run,              custom_destroy,
};
