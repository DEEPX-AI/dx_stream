#include <glib.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include "vnpu_common.h"
#include "dxvnpu_memory.h"
#include "dxs_pre_builtin.h"

#define GST_CAT_DEFAULT dxs_vnpu_debug
#define PTS_TRIES 4

struct dxs_pre {
    GstObject *log;
    uint32_t kind;
    uint32_t mw, mh, row_stride, keep;
    uint64_t size;
    vnpu_spec_t spec;      /* DXS_IN_VNPU */
    uint32_t color;
    DxvnPipelineOwner *owner;
    dxvnpu_pipeline_t pl;  /* standalone processor */
    uint32_t width, height;
    dxs_recti_t roi; /* cfg crop, w 0: none */
    int32_t bound;   /* DXS_IN_VNPU: device counted in streams[], else -1 */
};

/* DXS_IN_VNPU streams per device, host frames go to the least used */
static std::atomic<uint32_t> streams[VNPU_MAX_DEV];
static std::atomic<uint32_t> nonces{ 0 };

static int32_t least_used(uint64_t n_dev) noexcept
{
    int32_t best = 0;
    for (uint32_t i = 1; i < n_dev && i < VNPU_MAX_DEV; i++)
        if (streams[i].load() < streams[best].load())
            best = static_cast<int32_t>(i);
    return best;
}

static bool scale_ok(uint32_t from, uint32_t to) noexcept
{
    return static_cast<uint64_t>(from) <= static_cast<uint64_t>(to) * RGA_SCALE &&
           static_cast<uint64_t>(to) <= static_cast<uint64_t>(from) * RGA_SCALE;
}

static bool same_rect(const dxs_recti_t &a, const dxs_recti_t &b) noexcept
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

/* the rect read: crop (else the roi, else the frame) clipped, then even */
static dxs_recti_t read_rect(const dxs_src_frame_t *f, const dxs_recti_t *crop,
                             const dxs_recti_t &roi) noexcept
{
    const int64_t fw = f->width, fh = f->height;
    const dxs_recti_t *c = crop ? crop : roi.w ? &roi : nullptr;
    int64_t x0 = 0, y0 = 0, x1 = fw, y1 = fh;
    if (c) {
        x0 = std::max<int64_t>(c->x, 0);
        y0 = std::max<int64_t>(c->y, 0);
        x1 = std::min<int64_t>(static_cast<int64_t>(c->x) + c->w, fw);
        y1 = std::min<int64_t>(static_cast<int64_t>(c->y) + c->h, fh);
    }
    x0 &= ~1ll;
    y0 &= ~1ll;
    x1 &= ~1ll;
    y1 &= ~1ll;
    if (x1 < x0)
        x1 = x0;
    if (y1 < y0)
        y1 = y0;
    return dxs_recti_t{ static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1 - x0),
                        static_cast<int>(y1 - y0) };
}

/* libdxvnpu has no capability query: the processor limits are repeated here */
static int check(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                 char *msg) noexcept
{
    const uint32_t mw = cfg->width, mh = cfg->height;
    const bool dev = f->mem == DXS_MEM_VNPU;
    char why[192];
    const bool video = kind == DXS_OUT_FRAME || kind == DXS_OUT_DEVICE;
    if (video && (!dev || !dxs_pre_video_cfg(cfg) ||
                  (cfg->color != DXS_COLOR_NV12 && (kind == DXS_OUT_DEVICE || !dxs_pre_packed(cfg->color)))))
        std::snprintf(why, sizeof why, "device NV12 input and NV12 or host RGB/BGR output required");
    else if (video && dxs_pre_packed(cfg->color) && (!f->full_range || f->matrix != DXS_MATRIX_BT601))
        std::snprintf(why, sizeof why, "color conversion requires BT.601 full range");
    else if (kind != DXS_IN_VNPU && kind != DXS_IN_ADDR && !video)
        std::snprintf(why, sizeof why, "input kind %u", kind);
    else if (cfg->secondary)
        std::snprintf(why, sizeof why, "secondary mode (each object would upload the frame)");
    else if (mw % 2 || mh % 2 || mw < RGA_MIN_W || mw > RGA_MAX_OUT || mh < 2 ||
             mh > RGA_MAX_OUT)
        std::snprintf(why, sizeof why, "model input %ux%u is odd or outside %ux2..%ux%u", mw, mh,
                      RGA_MIN_W, RGA_MAX_OUT, RGA_MAX_OUT);
    else if (f->mem != DXS_MEM_CPU && !dev)
        std::snprintf(why, sizeof why, "frame memory %u", f->mem);
    else if (!dev && kind == DXS_IN_ADDR)
        /* a synchronous host-output round trip is ~10 ms, libyuv ~0.3 ms */
        std::snprintf(why, sizeof why, "host frames to host memory are faster on the CPU");
    else if (f->format == DXS_PIX_I420 || f->format > DXS_PIX_BGR ||
             (dev && f->format != DXS_PIX_NV12))
        std::snprintf(why, sizeof why, "pixel format %u (%s frame)", f->format,
                      dev ? "device" : "host");
    else if (dev && cfg->crop.w)
        std::snprintf(why, sizeof why, "device frames cannot be cropped (roi)");
    else if (dev && mw % 64)
        /* a decoder-fed processor hangs the device on other widths */
        std::snprintf(why, sizeof why,
                      "model input width %u is not a multiple of 64 (device frames)", mw);
    else if ((kind == DXS_IN_ADDR || (video && dxs_pre_packed(cfg->color))) &&
             (cfg->row_stride < mw * 3 || cfg->size < static_cast<uint64_t>(cfg->row_stride) * mh))
        std::snprintf(why, sizeof why, "model input row stride %u, size %llu", cfg->row_stride,
                      static_cast<unsigned long long>(cfg->size));
    else if (!f->width || !f->height)
        return DXS_OK; /* open caps: the size is checked at create */
    else if (f->width < RGA_MIN_W || f->width > RGA_MAX_IN || f->height < 2 ||
             f->height > RGA_MAX_IN || f->width % 16 || f->height % 2)
        std::snprintf(why, sizeof why,
                      "frame %ux%u (needs width a multiple of 16, even height, %ux2..%ux%u)",
                      f->width, f->height, RGA_MIN_W, RGA_MAX_IN, RGA_MAX_IN);
    else if (dev && f->stride[0] &&
             (f->stride[0] < f->width || f->stride[0] % 2 || f->slice_height < f->height ||
              f->slice_height % 2))
        std::snprintf(why, sizeof why, "device frame stride %u, rows %u", f->stride[0],
                      f->slice_height);
    else {
        const dxs_recti_t r = read_rect(f, nullptr, cfg->crop);
        if (r.w < static_cast<int>(RGA_MIN_W) || r.h < 2)
            std::snprintf(why, sizeof why, "roi %d,%d %dx%d (needs width >= %u)", r.x, r.y, r.w,
                          r.h, RGA_MIN_W);
        else if (!scale_ok(static_cast<uint32_t>(r.w), mw) ||
                 !scale_ok(static_cast<uint32_t>(r.h), mh))
            std::snprintf(why, sizeof why, "scaling %dx%d to %ux%u exceeds 1/%u..%ux", r.w, r.h,
                          mw, mh, RGA_SCALE, RGA_SCALE);
        else
            return DXS_OK;
    }
    std::snprintf(msg, DXS_MSG_LEN, "vnpu: processor cannot take the frame: %s", why);
    return DXS_ERR_FORMAT;
}

static int pre_available(uint32_t secondary, char msg[DXS_MSG_LEN]) noexcept
{
    if (secondary) {
        std::snprintf(msg, DXS_MSG_LEN,
                      "vnpu: secondary mode not supported (each object would upload the frame)");
        return DXS_ERR_FORMAT;
    }
    uint64_t n = 0;
    const int st = vnpu_devices(&n, msg);
    return st == DXS_ERR_DEVICE && n == 0 ? DXS_ERR_NOT_FOUND : st;
}

static int pre_probe(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                     char msg[DXS_MSG_LEN]) noexcept
{
    if (!f || !cfg) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: probe: bad argument");
        return DXS_ERR_INVALID;
    }
    const int st = check(f, cfg, kind, msg);
    GST_DEBUG_OBJECT(cfg->log, "probe kind=%u %ux%u format=%u mem=%u: %s", kind, f->width,
                     f->height, f->format, f->mem, st ? msg : "taken");
    return st;
}

/* Standalone processor with host or device output. */
static dxvnpu_status_t build_processor(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg,
                                      bool device_out, dxvnpu_pipeline_t *pl, const char **what) noexcept
{
    dxvnpu_config_t pc = nullptr;
    dxvnpu_status_t s;
    *what = "processor_config";
    (s = dxvnpu_processor_config_create(&pc)) ||
        (s = dxvnpu_processor_config_set_input_format(pc, f->width, f->height,
                                                      DXVNPU_COLOR_YUV420SP)) ||
        (s = dxvnpu_processor_config_set_output_format(
             pc, cfg->width, cfg->height,
             cfg->color == DXS_COLOR_NV12 ? DXVNPU_COLOR_YUV420SP :
             cfg->color == DXS_COLOR_BGR ? DXVNPU_COLOR_BGR888 : DXVNPU_COLOR_RGB888)) ||
        (s = dxvnpu_processor_config_set_keep_aspect_ratio(pc, cfg->keep_ratio ? 1 : 0)) ||
        (s = dxvnpu_processor_config_set_letterbox_color(pc, (cfg->pad_value & 0xff) *
                                                                 0x010101u)) ||
        (s = dxvnpu_config_set_device_buffer_mode(pc, 1, device_out));
    if (!s) {
        *what = "pipeline_create";
        s = dxvnpu_pipeline_create(pl, pc, DXVNPU_PIPELINE_FLAG_DIRECT_OUTPUT, f->device);
    }
    if (pc)
        dxvnpu_config_destroy(&pc);
    if (s)
        *pl = nullptr;
    return s;
}

static int pre_create(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                      dxs_pre_t **out, dxs_path_spec_t *spec, char msg[DXS_MSG_LEN]) noexcept
{
    if (!f || !cfg || !out || !spec || !f->width || !f->height) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: create: bad argument");
        return DXS_ERR_INVALID;
    }
    *out = nullptr;
    spec->size = 0;
    if (int st = check(f, cfg, kind, msg))
        return st;
    uint64_t n_dev = 0;
    if (int st = vnpu_devices(&n_dev, msg))
        return st;
    const bool dev = f->mem == DXS_MEM_VNPU;
    if (dev && (f->device < 0 || static_cast<uint64_t>(f->device) >= n_dev)) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: device frame on device %d, %llu present",
                      f->device, static_cast<unsigned long long>(n_dev));
        return DXS_ERR_FORMAT;
    }
    if (kind == DXS_IN_VNPU && cfg->device >= 0) {
        /* the processor output stays on its device: frame, processor, inference on one */
        if (static_cast<uint64_t>(cfg->device) >= n_dev || cfg->device >= int32_t(VNPU_MAX_DEV)) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: device %d not present (%llu devices)",
                          cfg->device, static_cast<unsigned long long>(n_dev));
            return DXS_ERR_NOT_FOUND;
        }
        if (dev && f->device != cfg->device) {
            std::snprintf(msg, DXS_MSG_LEN,
                          "vnpu: frames on device %d, inference on device %d", f->device,
                          cfg->device);
            return DXS_ERR_INVALID;
        }
    }

    auto *p = new dxs_pre();
    p->log = cfg->log;
    p->kind = kind;
    p->color = cfg->color;
    p->mw = cfg->width;
    p->mh = cfg->height;
    p->row_stride = cfg->row_stride;
    p->size = cfg->size;
    p->keep = cfg->keep_ratio ? 1 : 0;
    p->width = f->width;
    p->height = f->height;
    p->roi = cfg->crop;
    p->bound = -1;
    if (kind == DXS_IN_VNPU) {
        vnpu_spec_t &sp = p->spec;
        std::memset(&sp, 0, sizeof sp);
        sp.magic = VNPU_SPEC_MAGIC;
        sp.mem = f->mem;
        sp.format = f->format;
        sp.width = f->width;
        sp.height = f->height;
        sp.device = dev ? f->device : cfg->device >= 0 ? cfg->device : least_used(n_dev);
        sp.nonce = nonces.fetch_add(1);
        sp.color = cfg->color == DXS_COLOR_BGR ? DXS_COLOR_BGR : DXS_COLOR_RGB;
        sp.keep = p->keep;
        sp.pad = cfg->pad_value & 0xff;
        sp.crop = read_rect(f, nullptr, cfg->crop);
        std::memcpy(spec->bytes, &sp, sizeof sp);
        spec->size = sizeof sp;
        if (sp.device < int32_t(VNPU_MAX_DEV)) {
            p->bound = sp.device;
            streams[sp.device]++;
        }
    } else {
        const char *what = "";
        dxvnpu_status_t s = build_processor(f, cfg, kind == DXS_OUT_DEVICE, &p->pl, &what);
        if (s && s != DXVNPU_ERROR_INVALID_ARGUMENT) {
            GST_DEBUG_OBJECT(p->log, "processor pipeline: %s failed (%d %s), retrying once", what,
                             static_cast<int>(s), dxvnpu_status_string(s));
            g_usleep(200 * 1000);
            s = build_processor(f, cfg, kind == DXS_OUT_DEVICE, &p->pl, &what);
        }
        if (s) {
            int st = vnpu_fail(msg, what, s);
            delete p;
            return s == DXVNPU_ERROR_INVALID_ARGUMENT ? DXS_ERR_FORMAT : st;
        }
    }
    if (kind == DXS_OUT_DEVICE)
        p->owner = dxvn_owner_new(p->pl);
    GST_DEBUG_OBJECT(p->log, "create kind=%u %ux%u format=%u mem=%u to %ux%u device=%d", kind,
                     f->width, f->height, f->format, f->mem, p->mw, p->mh,
                     kind == DXS_IN_VNPU ? p->spec.device : f->device);
    *out = p;
    return DXS_OK;
}

/* packs the host planes into the direct input; 0 if it does not fit */
static size_t pack_planes(const dxs_src_frame_t *f, uint8_t *dst, size_t cap) noexcept
{
    const bool nv12 = f->format == DXS_PIX_NV12;
    const size_t row = nv12 ? f->width : static_cast<size_t>(f->width) * 3;
    const uint32_t rows[2] = { f->height, nv12 ? f->height / 2 : 0 };
    const size_t need = row * (rows[0] + rows[1]);
    if (cap < need)
        return 0;
    for (int p = 0; p < 2; p++) {
        const size_t stride = f->stride[p] ? f->stride[p] : row;
        if (stride == row) {
            std::memcpy(dst, f->data[p], row * rows[p]);
            dst += row * rows[p];
            continue;
        }
        for (uint32_t y = 0; y < rows[p]; y++, dst += row)
            std::memcpy(dst, f->data[p] + static_cast<size_t>(y) * stride, row);
    }
    return need;
}

static int run_slot(dxs_pre_t *p, const dxs_src_frame_t *f, const dxs_recti_t *crop,
                    const dxs_in_buf_t *dst, dxs_placement_t *pl, char *msg) noexcept
{
    auto *s = static_cast<vnpu_slot_t *>(dst->slot);
    const vnpu_spec_t &sp = p->spec;
    if (dst->kind != DXS_IN_VNPU || !s || !s->spec ||
        std::memcmp(s->spec, &sp, sizeof sp)) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: run: input is not from this stream's vnpu path");
        return DXS_ERR_INVALID;
    }
    const dxs_recti_t r = read_rect(f, crop, p->roi);
    if (f->mem != sp.mem || f->format != sp.format || f->width != sp.width ||
        f->height != sp.height || !same_rect(r, sp.crop)) {
        std::snprintf(msg, DXS_MSG_LEN,
                      "vnpu: frame %ux%u format %u crop %d,%d %dx%d, the path takes %ux%u format "
                      "%u crop %d,%d %dx%d", f->width, f->height, f->format, r.x, r.y, r.w, r.h,
                      sp.width, sp.height, sp.format, sp.crop.x, sp.crop.y, sp.crop.w, sp.crop.h);
        return DXS_ERR_FORMAT;
    }
    if (sp.mem == DXS_MEM_VNPU) {
        if (!f->handle) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: run: device frame without handle");
            return DXS_ERR_INVALID;
        }
        /* the claimed reference: a successful submit hands it to the pipeline */
        s->frame = static_cast<dxvnpu_buffer_t>(f->handle);
    } else {
        if (!s->in || !s->ptr || !f->data[0] || (f->format == DXS_PIX_NV12 && !f->data[1])) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: run: no planes or no direct input");
            return DXS_ERR_INVALID;
        }
        const size_t n = pack_planes(f, static_cast<uint8_t *>(s->ptr), s->cap);
        if (!n) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: direct input of %zu bytes too small for "
                          "%ux%u", s->cap, f->width, f->height);
            return DXS_ERR_FAILED;
        }
        const dxvnpu_frame_info_t fi = { f->width, f->height, f->width, f->height,
                                         vnpu_format(f->format) };
        dxvnpu_status_t st = dxvnpu_buffer_set_frame_info(s->in, &fi);
        if (st)
            return vnpu_fail(msg, "buffer_set_frame_info", st);
        if (!same_rect(r, dxs_recti_t{ 0, 0, static_cast<int>(f->width),
                                       static_cast<int>(f->height) })) {
            const dxvnpu_crop_t c = { 1, 0, static_cast<float>(r.x), static_cast<float>(r.y),
                                      static_cast<float>(r.w), static_cast<float>(r.h) };
            if ((st = dxvnpu_buffer_set_crop(s->in, &c)))
                return vnpu_fail(msg, "buffer_set_crop", st);
        }
        s->size = n;
    }
    pl->src = r;
    pl->dst = vnpu_place(p->mw, p->mh, static_cast<uint32_t>(r.w), static_cast<uint32_t>(r.h),
                         p->keep);
    return DXS_OK;
}

/* Device frame -> processor -> device memory or mapped planes. */
static int run_processor(dxs_pre_t *p, const dxs_src_frame_t *f, const dxs_recti_t *crop,
                        const dxs_in_buf_t *dst, dxs_placement_t *pl, char *msg) noexcept
{
    if (dst->kind != p->kind || (p->kind != DXS_OUT_DEVICE && (!dst->data || dst->size < p->size)) ||
        (p->kind == DXS_OUT_DEVICE && !dst->slot) ||
        (p->kind == DXS_OUT_FRAME && !dxs_pre_frame_ok(dst, p->color, p->mw, p->mh, p->row_stride))) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: run: bad destination");
        return DXS_ERR_INVALID;
    }
    const dxs_recti_t whole = { 0, 0, static_cast<int>(f->width), static_cast<int>(f->height) };
    if (f->mem != DXS_MEM_VNPU || f->format != DXS_PIX_NV12 || f->width != p->width ||
        f->height != p->height || (crop && !same_rect(read_rect(f, crop, p->roi), whole))) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: frame %ux%u mem %u (crop %s), the processor takes "
                      "whole %ux%u device frames", f->width, f->height, f->mem,
                      crop ? "set" : "none", p->width, p->height);
        return DXS_ERR_FORMAT;
    }
    auto h = static_cast<dxvnpu_buffer_t>(f->handle);
    if (!h) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: run: device frame without handle");
        return DXS_ERR_INVALID;
    }
    uint64_t pts = 0;
    const bool has_pts = dxvnpu_buffer_get_pts(h, &pts) == DXVNPU_OK;
    dxvnpu_status_t s = dxvnpu_pipeline_put_buffer(p->pl, h, VNPU_SUBMIT_MS);
    if (s)
        return vnpu_fail(msg, "pipeline_put_buffer", s);
    dxvnpu_buffer_t o = nullptr;
    /* an output left over by an earlier timed-out run carries another pts */
    for (int i = 0; i < PTS_TRIES; i++) {
        if ((s = dxvnpu_pipeline_get_buffer(p->pl, &o, VNPU_SUBMIT_MS)))
            return vnpu_fail(msg, "pipeline_get_buffer", s);
        uint64_t got = 0;
        if (!has_pts || dxvnpu_buffer_get_pts(o, &got) || got == pts)
            break;
        GST_DEBUG_OBJECT(p->log, "stale processor output dropped: device pts %" G_GUINT64_FORMAT
                         ", waiting for %" G_GUINT64_FORMAT, got, pts);
        dxvnpu_buffer_release(&o);
        o = nullptr;
    }
    if (!o) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: processor output pts does not match the frame");
        return DXS_ERR_FAILED;
    }
    if (p->kind == DXS_OUT_DEVICE) {
        auto *output = static_cast<dxs_device_output_t *>(dst->slot);
        dxvnpu_frame_info_t fi{};
        s = dxvnpu_buffer_get_frame_info(o, &fi);
        if (s || fi.format != DXVNPU_COLOR_YUV420SP || fi.width != p->mw || fi.height != p->mh ||
            fi.stride < fi.width || fi.slice_height < fi.height) {
            dxvnpu_buffer_release(&o);
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: invalid device output layout");
            return DXS_ERR_FAILED;
        }
        uint32_t n = 1;
        while (n < output->relays && dxvnpu_buffer_ref(o) == DXVNPU_OK)
            ++n;
        if (n < output->relays) {
            dxvnpu_buffer_release(&o);
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: could not reserve all device relays");
            return DXS_ERR_FAILED;
        }
        output->memory = dxvn_memory_wrap(o, fi, f->device, p->owner, n);
        pl->src = whole;
        pl->dst = vnpu_place(p->mw, p->mh, f->width, f->height, 0);
        return DXS_OK;
    }
    const void *base = nullptr;
    size_t size = 0;
    dxvnpu_frame_info_t fi{};
    int st = DXS_OK;
    if ((s = dxvnpu_buffer_view(o, &base, &size)))
        st = vnpu_fail(msg, "buffer_view", s);
    else if ((s = dxvnpu_buffer_get_frame_info(o, &fi)))
        st = vnpu_fail(msg, "buffer_get_frame_info", s);
    else if (p->kind == DXS_OUT_FRAME && p->color == DXS_COLOR_NV12) {
        const size_t pitch = fi.stride ? fi.stride : fi.width;
        const size_t rows = fi.slice_height ? fi.slice_height : fi.height;
        if (!base || fi.format != DXVNPU_COLOR_YUV420SP || fi.width != p->mw ||
            fi.height != p->mh || pitch < p->mw || rows < p->mh ||
            rows + p->mh / 2 > size / pitch) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: invalid NV12 processor output");
            st = DXS_ERR_FAILED;
        } else {
            auto *d = static_cast<dxs_dst_frame_t *>(dst->slot);
            for (int i = 0; i < 2; ++i) {
                auto *src = static_cast<const uint8_t *>(base) + i * pitch * rows;
                for (uint32_t y = 0; y < (p->mh >> i); ++y)
                    std::memcpy(d->data[i] + size_t(y) * d->stride[i], src + y * pitch, p->mw);
            }
        }
    } else {
        /* host output stride is in pixels (64-aligned) */
        const size_t row = static_cast<size_t>(p->mw) * 3;
        const size_t src_stride = static_cast<size_t>(fi.stride ? fi.stride : fi.width) * 3;
        if (!base || fi.width != p->mw || fi.height != p->mh || src_stride < row ||
            size < src_stride * (p->mh - 1) + row) {
            std::snprintf(msg, DXS_MSG_LEN, "vnpu: processor output %ux%u stride %u, %zu bytes; "
                          "expected %ux%u", fi.width, fi.height, fi.stride, size, p->mw, p->mh);
            st = DXS_ERR_FAILED;
        } else {
            auto *d = static_cast<uint8_t *>(dst->data);
            const auto *src = static_cast<const uint8_t *>(base);
            if (src_stride == p->row_stride)
                std::memcpy(d, src, src_stride * (p->mh - 1) + row);
            else
                for (uint32_t y = 0; y < p->mh; y++)
                    std::memcpy(d + static_cast<size_t>(y) * p->row_stride,
                                src + static_cast<size_t>(y) * src_stride, row);
        }
    }
    dxvnpu_buffer_release(&o);
    if (st)
        return st;
    pl->src = whole;
    pl->dst = vnpu_place(p->mw, p->mh, f->width, f->height, p->keep);
    return DXS_OK;
}

static int pre_run(dxs_pre_t *p, const dxs_src_frame_t *f, const dxs_recti_t *crop,
                   const dxs_pre_target_t *target, const dxs_in_buf_t *dst, dxs_placement_t *pl,
                   char msg[DXS_MSG_LEN]) noexcept
{
    (void)target;
    if (!p || !f || !dst || !pl) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: run: bad argument");
        return DXS_ERR_INVALID;
    }
    GST_TRACE_OBJECT(p->log, "run %ux%u crop=%d", f->width, f->height, crop != nullptr);
    return p->kind == DXS_IN_VNPU ? run_slot(p, f, crop, dst, pl, msg)
                                  : run_processor(p, f, crop, dst, pl, msg);
}

static void pre_destroy(dxs_pre_t *p) noexcept
{
    if (!p)
        return;
    GST_DEBUG_OBJECT(p->log, "destroy kind=%u", p->kind);
    if (p->bound >= 0)
        streams[p->bound]--;
    if (p->pl) {
        /* outputs of timed-out runs */
        dxvnpu_buffer_t o = nullptr;
        while (dxvnpu_pipeline_get_buffer(p->pl, &o, 0) == DXVNPU_OK && o) {
            dxvnpu_buffer_release(&o);
            o = nullptr;
        }
        if (p->owner)
            dxvn_owner_unref(p->owner);
        else
            dxvnpu_pipeline_destroy(&p->pl);
    }
    delete p;
}

const dxs_preprocess_ops_t vnpu_pre_ops = {
    "vnpu",
    DXS_MEM_BIT(DXS_MEM_CPU) | DXS_MEM_BIT(DXS_MEM_VNPU),
    DXS_IN_BIT(DXS_IN_VNPU) | DXS_IN_BIT(DXS_IN_ADDR) | DXS_IN_BIT(DXS_OUT_FRAME) | DXS_IN_BIT(DXS_OUT_DEVICE),
    pre_available,
    pre_probe,
    pre_create,
    pre_run,
    pre_destroy,
};
