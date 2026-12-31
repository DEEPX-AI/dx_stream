#include "mem_adapter.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>
#include <gst/allocators/gstdmabuf.h>

#define DMABUF_FEATURE "memory:DMABuf"
/* plain videoconvert passes tiled caps through (video/x-raw(ANY)); a format forces a detile */

/* DRM_FORMAT_MOD_BROADCOM_SAND128_COL_HEIGHT without libdrm headers */
static uint64_t sand_modifier(uint64_t col_height)
{
    return (0x07ULL << 56) | ((col_height & 0xffffffffffffULL) << 8) | 4;
}

bool mem_is_sand(uint64_t modifier)
{
    return (modifier >> 56) == 0x07 && (modifier & 0xff) == 4;
}

static const char *const PIX_NAMES[] = { "NV12", "I420", "RGB", "BGR" };

const char *mem_pix_name(uint32_t pix)
{
    return pix <= DXS_PIX_BGR ? PIX_NAMES[pix] : "?";
}

const char *mem_name(uint32_t mem)
{
    switch (mem) {
    case DXS_MEM_CPU: return "cpu";
    case DXS_MEM_VNPU: return "vnpu";
    case DXS_MEM_DMABUF: return "dmabuf";
    default: return "?";
    }
}

static bool pix_from_gst(const char *s, uint32_t *pix, bool *sand)
{
    *sand = false;
    for (uint32_t i = 0; i <= DXS_PIX_BGR; i++)
        if (std::strcmp(s, PIX_NAMES[i]) == 0) {
            *pix = i;
            return true;
        }
    if (std::strcmp(s, "NV12_128C8") == 0) {
        *pix = DXS_PIX_NV12;
        *sand = true;
        return true;
    }
    return false;
}

/* "FOURCC[:0xMODIFIER]" */
bool mem_pix_from_drm(const char *s, uint32_t *pix, uint64_t *mod)
{
    static const struct {
        const char *fourcc;
        uint32_t pix;
    } map[] = {
        { "NV12", DXS_PIX_NV12 },
        { "YU12", DXS_PIX_I420 },
        { "RG24", DXS_PIX_BGR }, /* DRM byte order is little endian */
        { "BG24", DXS_PIX_RGB },
    };
    const char *colon = std::strchr(s, ':');
    const size_t n = colon ? static_cast<size_t>(colon - s) : std::strlen(s);
    *mod = 0;
    if (colon) {
        const char *digits = colon + 1;
        if (g_str_has_prefix(digits, "0x") || g_str_has_prefix(digits, "0X"))
            digits += 2;
        const size_t len = std::strlen(digits);
        if (len == 0 || len > 16 || std::strspn(digits, "0123456789abcdefABCDEF") != len)
            return false;
        *mod = std::strtoull(digits, nullptr, 16);
    }
    for (const auto &m : map)
        if (n == 4 && std::strncmp(s, m.fourcc, 4) == 0) {
            *pix = m.pix;
            return true;
        }
    return false;
}

static uint32_t n_planes(uint32_t pix)
{
    return pix == DXS_PIX_NV12 ? 2 : pix == DXS_PIX_I420 ? 3 : 1;
}

/* false: a memory feature no preprocessor reads */
static bool feature_mem(const GstCapsFeatures *f, uint32_t *mem)
{
    *mem = DXS_MEM_CPU;
    if (!f || gst_caps_features_is_any(f))
        return !f;
    if (gst_caps_features_contains(f, DXS_VNPU_CAPS_FEATURE)) {
        *mem = DXS_MEM_VNPU;
        return true;
    }
    if (gst_caps_features_contains(f, DMABUF_FEATURE)) {
        *mem = DXS_MEM_DMABUF;
        return true;
    }
    for (guint i = 0; i < gst_caps_features_get_size(f); i++) {
        const gchar *n = gst_caps_features_get_nth(f, i);
        if (g_str_has_prefix(n, "memory:") && std::strcmp(n, GST_CAPS_FEATURE_MEMORY_SYSTEM_MEMORY))
            return false;
    }
    return true;
}

static void set_colorimetry(const GstVideoColorimetry &c, dxs_src_frame_t *f)
{
    f->matrix = c.matrix == GST_VIDEO_COLOR_MATRIX_BT709      ? DXS_MATRIX_BT709
                : c.matrix == GST_VIDEO_COLOR_MATRIX_BT2020 ? DXS_MATRIX_BT2020
                                                            : DXS_MATRIX_BT601;
    f->full_range = c.range == GST_VIDEO_COLOR_RANGE_0_255;
}

static void frame_init(dxs_src_frame_t *f)
{
    *f = dxs_src_frame_t{};
    for (int &fd : f->fd)
        fd = -1;
    f->device = -1;
}

bool mem_caps_parse(const GstCaps *caps, mem_caps_t *mc, char msg[DXS_MSG_LEN])
{
    *mc = mem_caps_t();
    if (!caps || gst_caps_get_size(caps) != 1 || !gst_caps_is_fixed(caps)) {
        std::snprintf(msg, DXS_MSG_LEN, "caps not fixed");
        return false;
    }
    const GstStructure *s = gst_caps_get_structure(caps, 0);
    const GstCapsFeatures *feats = gst_caps_get_features(caps, 0);
    const char *fmt = gst_structure_get_string(s, "format");
    if (!feature_mem(feats, &mc->mem) || !gst_structure_has_name(s, "video/x-raw") || !fmt) {
        gchar *str = gst_caps_to_string(caps);
        std::snprintf(msg, DXS_MSG_LEN, "unsupported caps %s", str);
        g_free(str);
        return false;
    }
    GstStructure *plain = gst_structure_copy(s);
    bool ok;
    if (std::strcmp(fmt, "DMA_DRM") == 0) {
        const char *drm = gst_structure_get_string(s, "drm-format");
        ok = drm && mem_pix_from_drm(drm, &mc->pix, &mc->modifier);
        gst_structure_remove_field(plain, "drm-format");
    } else {
        ok = pix_from_gst(fmt, &mc->pix, &mc->sand);
        if (mc->sand) {
            mc->mem = DXS_MEM_DMABUF;
            mc->modifier = sand_modifier(0);
        }
    }
    if (!ok) {
        const char *drm = gst_structure_get_string(s, "drm-format");
        std::snprintf(msg, DXS_MSG_LEN, "unsupported format %s", drm ? drm : fmt);
        gst_structure_free(plain);
        return false;
    }
    gst_structure_set(plain, "format", G_TYPE_STRING, mem_pix_name(mc->pix), nullptr);
    GstCaps *pc = gst_caps_new_full(plain, nullptr);
    ok = gst_video_info_from_caps(&mc->info, pc);
    gst_caps_unref(pc);
    if (!ok)
        std::snprintf(msg, DXS_MSG_LEN, "cannot parse video caps");
    return ok;
}

bool mem_caps_is_dmabuf(const GstCaps *caps)
{
    if (!caps || gst_caps_is_any(caps))
        return false;
    for (guint i = 0; i < gst_caps_get_size(caps); i++) {
        const GstCapsFeatures *f = gst_caps_get_features(caps, i);
        const char *fmt = gst_structure_get_string(gst_caps_get_structure(caps, i), "format");
        if ((f && !gst_caps_features_is_any(f) && gst_caps_features_contains(f, DMABUF_FEATURE)) ||
            (fmt && std::strcmp(fmt, "NV12_128C8") == 0))
            return true;
    }
    return false;
}

static std::vector<std::string> strings(const GstStructure *s, const char *field)
{
    std::vector<std::string> out;
    const GValue *v = gst_structure_get_value(s, field);
    if (v && G_VALUE_HOLDS_STRING(v)) {
        out.emplace_back(g_value_get_string(v));
    } else if (v && GST_VALUE_HOLDS_LIST(v)) {
        for (guint i = 0; i < gst_value_list_get_size(v); i++) {
            const GValue *e = gst_value_list_get_value(v, i);
            if (G_VALUE_HOLDS_STRING(e))
                out.emplace_back(g_value_get_string(e));
        }
    }
    return out;
}

static void set_strings(GstStructure *s, const char *field, const std::vector<std::string> &v)
{
    if (v.size() == 1) {
        gst_structure_set(s, field, G_TYPE_STRING, v[0].c_str(), nullptr);
        return;
    }
    GValue list = G_VALUE_INIT;
    g_value_init(&list, GST_TYPE_LIST);
    for (const std::string &e : v) {
        GValue x = G_VALUE_INIT;
        g_value_init(&x, G_TYPE_STRING);
        g_value_set_string(&x, e.c_str());
        gst_value_list_append_and_take_value(&list, &x);
    }
    gst_structure_take_value(s, field, &list);
}

GstCaps *mem_caps_filter(const GstCaps *caps,
                         const std::function<bool(const dxs_src_frame_t &)> &accept)
{
    if (gst_caps_is_any(caps))
        return gst_caps_copy(caps);
    GstCaps *dma = gst_caps_new_empty(), *rest = gst_caps_new_empty();
    for (guint i = 0; i < gst_caps_get_size(caps); i++) {
        const GstStructure *s = gst_caps_get_structure(caps, i);
        const GstCapsFeatures *feats = gst_caps_get_features(caps, i);
        GstCapsFeatures *fc = feats ? gst_caps_features_copy(feats) : nullptr;
        if (!gst_structure_has_name(s, "video/x-raw")) {
            gst_caps_append_structure_full(rest, gst_structure_copy(s), fc);
            continue;
        }
        uint32_t mem;
        if (!feature_mem(feats, &mem)) {
            if (fc)
                gst_caps_features_free(fc);
            continue;
        }
        dxs_src_frame_t f;
        frame_init(&f);
        gint w = 0, h = 0;
        if (gst_structure_get_int(s, "width", &w) && w > 0)
            f.width = static_cast<uint32_t>(w);
        if (gst_structure_get_int(s, "height", &h) && h > 0)
            f.height = static_cast<uint32_t>(h);
        if (const char *c = gst_structure_get_string(s, "colorimetry")) {
            GstVideoColorimetry ci;
            if (gst_video_colorimetry_from_string(&ci, c))
                set_colorimetry(ci, &f);
        }
        auto try_frame = [&](uint32_t pix, uint32_t fmem, uint64_t mod, bool detile = true) {
            f.format = pix;
            f.mem = fmem;
            f.modifier = mod;
            f.n_planes = n_planes(pix);
            if (accept(f))
                return true;
            if (!detile || !mem_is_sand(mod))
                return false;
            /* SAND that the CPU detiles */
            f.mem = DXS_MEM_CPU;
            f.modifier = 0;
            return accept(f);
        };
        std::vector<std::string> fmts = strings(s, "format");
        if (!gst_structure_has_field(s, "format")) /* open: narrow to what is taken */
            fmts.assign(std::begin(PIX_NAMES), std::end(PIX_NAMES));
        std::vector<std::string> keep_fmts, keep_drm;
        bool has_drm = false;
        for (const std::string &fmt : fmts) {
            uint32_t pix;
            bool sand;
            if (fmt == "DMA_DRM") {
                if (mem != DXS_MEM_DMABUF)
                    continue;
                has_drm = true;
                std::vector<std::string> drms = strings(s, "drm-format");
                /* open: narrow to what a preprocessor reads as dmabuf */
                const bool open_drm = !gst_structure_has_field(s, "drm-format");
                if (open_drm)
                    drms = { "NV12", "YU12", "RG24", "BG24", "NV12:0x0700000000000004" };
                for (const std::string &d : drms) {
                    uint64_t mod;
                    if (mem_pix_from_drm(d.c_str(), &pix, &mod) && try_frame(pix, mem, mod, !open_drm))
                        keep_drm.push_back(d);
                }
                if (!keep_drm.empty())
                    keep_fmts.push_back(fmt);
            } else if (pix_from_gst(fmt.c_str(), &pix, &sand) &&
                       try_frame(pix, sand ? static_cast<uint32_t>(DXS_MEM_DMABUF) : mem,
                                 sand ? sand_modifier(0) : 0)) {
                keep_fmts.push_back(fmt);
            }
        }
        if (keep_fmts.empty()) {
            if (fc)
                gst_caps_features_free(fc);
            continue;
        }
        GstStructure *ns = gst_structure_copy(s);
        set_strings(ns, "format", keep_fmts);
        if (has_drm && !keep_drm.empty())
            set_strings(ns, "drm-format", keep_drm);
        const bool is_dma = mem == DXS_MEM_DMABUF ||
                            std::find(keep_fmts.begin(), keep_fmts.end(), "NV12_128C8") !=
                                keep_fmts.end();
        gst_caps_append_structure_full(is_dma ? dma : rest, ns, fc);
    }
    gst_caps_append(dma, rest);
    return dma;
}

static void plane_fd(GstBuffer *buf, uint64_t off, int *fd, uint64_t *offset)
{
    guint idx, len;
    gsize skip;
    *fd = -1;
    *offset = 0;
    if (!gst_buffer_find_memory(buf, off, 1, &idx, &len, &skip))
        return;
    GstMemory *mem = gst_buffer_peek_memory(buf, idx);
    if (!gst_is_dmabuf_memory(mem))
        return;
    *fd = gst_dmabuf_memory_get_fd(mem);
    *offset = mem->offset + skip;
}

static bool import_sand(GstBuffer *buf, const mem_caps_t *mc, mem_frame_t *m,
                        char msg[DXS_MSG_LEN])
{
    dxs_src_frame_t *f = &m->f;
    const GstVideoMeta *vm = gst_buffer_get_video_meta(buf);
    const guint n = gst_buffer_n_memory(buf);
    if (n != 2 && !(vm && vm->n_planes >= 2)) {
        std::snprintf(msg, DXS_MSG_LEN, "NV12_128C8 plane layout unknown");
        return false;
    }
    const uint64_t col = (static_cast<uint64_t>(f->width) + 127) / 128 * 128;
    uint64_t col_height[2] = {};
    for (guint i = 0; i < 2; i++) {
        GstMemory *mem;
        gsize size, skip = 0;
        if (n == 2) {
            mem = gst_buffer_peek_memory(buf, i);
            size = mem->size;
            m->buf_offset[i] = i ? gst_buffer_peek_memory(buf, 0)->size : 0;
        } else {
            guint idx, len;
            if (!gst_buffer_find_memory(buf, vm->offset[i], 1, &idx, &len, &skip)) {
                std::snprintf(msg, DXS_MSG_LEN, "NV12_128C8 plane %u not found", i);
                return false;
            }
            mem = gst_buffer_peek_memory(buf, idx);
            size = i == 0 ? vm->offset[1] - vm->offset[0] : mem->size - skip;
            m->buf_offset[i] = vm->offset[i];
        }
        col_height[i] = size / col;
        f->fd[i] = gst_dmabuf_memory_get_fd(mem);
        f->offset[i] = mem->offset + skip;
        f->stride[i] = static_cast<uint32_t>(col_height[i]);
    }
    f->mem = DXS_MEM_DMABUF;
    /* the negotiated modifier: drivers list SAND128 without col_height and read it from the pitch */
    f->modifier = mc->modifier;
    return true;
}

/* SAND128 frame read by the CPU: copied linear into m->detiled. Planes are laid out as in
 * import_sand: each its own run of 128-byte columns, column height = plane size / column bytes. */
static bool detile_sand(GstBuffer *buf, mem_frame_t *m, char msg[DXS_MSG_LEN])
{
    dxs_src_frame_t *f = &m->f;
    const GstVideoMeta *vm = gst_buffer_get_video_meta(buf);
    const gsize total = gst_buffer_get_size(buf);
    gsize off[2];
    if (vm && vm->n_planes >= 2) {
        off[0] = vm->offset[0];
        off[1] = vm->offset[1];
    } else if (gst_buffer_n_memory(buf) == 2) {
        off[0] = 0;
        off[1] = gst_buffer_peek_memory(buf, 0)->size;
    } else {
        std::snprintf(msg, DXS_MSG_LEN, "SAND frame plane layout unknown (no GstVideoMeta)");
        return false;
    }
    const uint32_t w = f->width, bw = (w + 1) & ~1u;
    const uint32_t rows[2] = { f->height, (f->height + 1) / 2 };
    const gsize col = (bw + 127) / 128 * 128;
    const gsize end[2] = { off[1], total };
    uint64_t col_height[2] = {};
    for (int i = 0; i < 2; i++) {
        col_height[i] = end[i] > off[i] ? (end[i] - off[i]) / col : 0;
        if (col_height[i] < rows[i]) {
            std::snprintf(msg, DXS_MSG_LEN,
                          "SAND plane %d holds %" G_GUINT64_FORMAT " rows, %u needed", i,
                          static_cast<guint64>(col_height[i]), rows[i]);
            return false;
        }
    }
    m->detiled.resize(static_cast<size_t>(bw) * (rows[0] + rows[1]));
    GstMapInfo mi;
    if (!gst_buffer_map(buf, &mi, GST_MAP_READ)) {
        std::snprintf(msg, DXS_MSG_LEN, "cannot map SAND frame");
        return false;
    }
    for (int i = 0; i < 2; i++) {
        const uint8_t *src = mi.data + off[i];
        uint8_t *dst = m->detiled.data() + (i ? static_cast<size_t>(bw) * rows[0] : 0);
        const uint32_t pw = i ? bw : w;
        for (uint32_t x = 0; x < pw; x += 128) {
            const uint8_t *c = src + x * col_height[i];
            const size_t n = std::min<uint32_t>(128, pw - x);
            for (uint32_t y = 0; y < rows[i]; y++)
                std::memcpy(dst + static_cast<size_t>(y) * bw + x, c + y * 128, n);
        }
        f->data[i] = dst;
        f->stride[i] = bw;
        m->buf_offset[i] = i ? static_cast<uint64_t>(bw) * rows[0] : 0;
    }
    gst_buffer_unmap(buf, &mi);
    f->mem = DXS_MEM_CPU;
    f->modifier = 0;
    return true;
}

bool mem_frame_import(GstBuffer *buf, const mem_caps_t *mc, mem_frame_t *m,
                      char msg[DXS_MSG_LEN])
{
    *m = mem_frame_t();
    dxs_src_frame_t *f = &m->f;
    frame_init(f);
    f->format = mc->pix;
    f->n_planes = n_planes(mc->pix);
    f->width = GST_VIDEO_INFO_WIDTH(&mc->info);
    f->height = GST_VIDEO_INFO_HEIGHT(&mc->info);
    set_colorimetry(mc->info.colorimetry, f);
    if (DxsVnpuMemory *v = dxs_vnpu_memory_get(buf)) {
        /* the relay is claimed by the caller right before run */
        m->vnpu = v;
        f->mem = DXS_MEM_VNPU;
        f->format = DXS_PIX_NV12;
        f->n_planes = 2;
        f->width = v->width;
        f->height = v->height;
        f->stride[0] = f->stride[1] = v->stride;
        f->slice_height = v->slice_height;
        f->device = v->device;
        f->handle = v->handle;
        return true;
    }
    const guint n = gst_buffer_n_memory(buf);
    bool all_dmabuf = n > 0;
    for (guint i = 0; i < n && all_dmabuf; i++)
        all_dmabuf = gst_is_dmabuf_memory(gst_buffer_peek_memory(buf, i));
    if (mem_is_sand(mc->modifier) && (!all_dmabuf || mc->mem == DXS_MEM_CPU))
        return detile_sand(buf, m, msg);
    /* DMA_DRM SAND too: GstVideoMeta strides are tile-encoded, not column heights */
    if (mem_is_sand(mc->modifier))
        return import_sand(buf, mc, m, msg);
    if (mc->mem == DXS_MEM_DMABUF && all_dmabuf) {
        const GstVideoMeta *vm = gst_buffer_get_video_meta(buf);
        bool ok = true;
        for (uint32_t i = 0; i < f->n_planes && ok; i++) {
            m->buf_offset[i] = vm ? vm->offset[i] : GST_VIDEO_INFO_PLANE_OFFSET(&mc->info, i);
            f->stride[i] = static_cast<uint32_t>(vm ? vm->stride[i]
                                                    : GST_VIDEO_INFO_PLANE_STRIDE(&mc->info, i));
            plane_fd(buf, m->buf_offset[i], &f->fd[i], &f->offset[i]);
            ok = f->fd[i] >= 0;
        }
        if (ok) {
            f->mem = DXS_MEM_DMABUF;
            f->modifier = mc->modifier;
            return true;
        }
        frame_init(f);
        f->format = mc->pix;
        f->n_planes = n_planes(mc->pix);
        f->width = GST_VIDEO_INFO_WIDTH(&mc->info);
        f->height = GST_VIDEO_INFO_HEIGHT(&mc->info);
        set_colorimetry(mc->info.colorimetry, f);
    }
    /* e.g. Pi5 v4l2 decoders copy conformance-window frames to system memory, still tiled;
     * SAND is detiled above, other tilings have no CPU path */
    if (mc->modifier) {
        std::snprintf(msg, DXS_MSG_LEN,
                      "tiled frame (modifier 0x%016" G_GINT64_MODIFIER
                      "x) not in dmabuf memory; %s",
                      static_cast<guint64>(mc->modifier), TILED_HINT);
        return false;
    }
    GstVideoInfo info = mc->info;
    if (!gst_video_frame_map(&m->vf, &info, buf, GST_MAP_READ)) {
        std::snprintf(msg, DXS_MSG_LEN, "cannot map frame");
        return false;
    }
    m->mapped = true;
    f->mem = DXS_MEM_CPU;
    for (uint32_t i = 0; i < f->n_planes; i++) {
        f->data[i] = static_cast<const uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&m->vf, i));
        f->stride[i] = static_cast<uint32_t>(GST_VIDEO_FRAME_PLANE_STRIDE(&m->vf, i));
        m->buf_offset[i] = GST_VIDEO_FRAME_PLANE_OFFSET(&m->vf, i);
        plane_fd(buf, m->buf_offset[i], &f->fd[i], &f->offset[i]);
    }
    return true;
}

void mem_frame_release(mem_frame_t *m)
{
    if (m->mapped)
        gst_video_frame_unmap(&m->vf);
    m->mapped = false;
    m->vnpu = nullptr;
}

bool mem_key_t::operator==(const mem_key_t &o) const
{
    for (int i = 0; i < DXS_MAX_PLANES; i++)
        if (stride[i] != o.stride[i] || buf_offset[i] != o.buf_offset[i])
            return false;
    return format == o.format && width == o.width && height == o.height && mem == o.mem &&
           n_planes == o.n_planes && has_fd == o.has_fd && slice_height == o.slice_height &&
           device == o.device && modifier == o.modifier;
}

mem_key_t mem_key(const mem_frame_t *m)
{
    const dxs_src_frame_t &f = m->f;
    mem_key_t k;
    k.format = f.format;
    k.width = f.width;
    k.height = f.height;
    k.mem = f.mem;
    k.n_planes = f.n_planes;
    for (int i = 0; i < DXS_MAX_PLANES; i++) {
        k.stride[i] = f.stride[i];
        k.buf_offset[i] = m->buf_offset[i];
        if (f.fd[i] >= 0)
            k.has_fd |= 1u << i;
    }
    k.slice_height = f.slice_height;
    k.device = f.device;
    k.modifier = f.modifier;
    return k;
}
