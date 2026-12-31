#include <gmodule.h>
#include <gst/gst.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <new>
#include <vector>
#include <rga/im2d.hpp>
#include "dxs_infer_ops.h"
#include "dxs_module.h"
#include "dxs_pre_builtin.h"
#include "dxs_transform.h"
#if __has_include(<linux/dma-heap.h>)
#include <linux/dma-heap.h>
#else
#include <linux/types.h>
struct dma_heap_allocation_data {
    __u64 len;
    __u32 fd;
    __u32 fd_flags;
    __u64 heap_flags;
};
#define DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct dma_heap_allocation_data)
#endif

GST_DEBUG_CATEGORY_STATIC(dxs_rga_debug);
#define GST_CAT_DEFAULT dxs_rga_debug

/* NV12 dmabuf frames -> packed RGB / BGR model input on the RK3588 RGA3 cores (librga).
 *
 * The RGA2 core addresses 32 bits only and a job with a buffer above 4 GB on it took the
 * kernel down, so: librga gets dmabuf fds only (never CPU addresses), every job is pinned to
 * the RGA3 cores (IOMMU, 40-bit), every RGA3 limit is checked here before a job is submitted
 * (imcheck before each job too) and declined with FORMAT, and buffers allocated here come
 * from the system-dma32 heap, else the cma heap (kernels without the Rockchip heaps, e.g.
 * Radxa 6.1.84). RGA3 has no color fill: the letterbox bands are CPU writes.
 *
 * DXS_IN_FD writes the model input dmabuf directly when its rows suit the RGA3 (pitch a
 * multiple of 16 pixels, offset a whole row); otherwise, and for DXS_IN_ADDR, the content
 * goes to a heap scratch the CPU copies from. Only the scratch needs a heap, so a missing
 * heap fails create (the stream falls back), not available. */

/* librga is opened at run time (librga.so.2 from the librga2 package, else librga.so) so the
 * module does not link it; g_module_check_init below fails the module load when neither opens */
namespace rga {
decltype(&::releasebuffer_handle) releasebuffer_handle;
decltype(&::wrapbuffer_handle_t) wrapbuffer_handle_t;
decltype(&::imcheck_t) imcheck_t;
decltype(&::imconfig) imconfig;
decltype(&::imStrError_t) imStrError_t;
decltype(&::querystring) querystring;
rga_buffer_handle_t (*importbuffer_fd)(int fd, int size);
IM_STATUS (*improcess)(rga_buffer_t, rga_buffer_t, rga_buffer_t, im_rect, im_rect, im_rect, int,
                       int *, im_opt_t *, int);

/* the C++ overloads are exported mangled */
const struct {
    const char *name;
    void **fn;
} SYMBOLS[] = {
    { "releasebuffer_handle", reinterpret_cast<void **>(&releasebuffer_handle) },
    { "wrapbuffer_handle_t", reinterpret_cast<void **>(&wrapbuffer_handle_t) },
    { "imcheck_t", reinterpret_cast<void **>(&imcheck_t) },
    { "imconfig", reinterpret_cast<void **>(&imconfig) },
    { "imStrError_t", reinterpret_cast<void **>(&imStrError_t) },
    { "querystring", reinterpret_cast<void **>(&querystring) },
    { "_Z15importbuffer_fdii", reinterpret_cast<void **>(&importbuffer_fd) },
    { "_Z9improcess12rga_buffer_tS_S_7im_rectS0_S0_iPiP6im_opti",
      reinterpret_cast<void **>(&improcess) },
};
const char *const FILES[] = { "librga.so.2", "librga.so" };

/* nullptr when loaded, else why not (static buffer) */
const char *load() noexcept
{
    static char why[512];
    std::string tried;
    for (const char *file : FILES) {
        void *h = dlopen(file, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            const char *e = dlerror();
            tried += tried.empty() ? "" : "; ";
            tried += e ? e : file;
            continue;
        }
        const char *missing = nullptr;
        for (const auto &s : SYMBOLS)
            if (!(*s.fn = dlsym(h, s.name)) && !missing)
                missing = s.name;
        if (!missing) {
            GST_INFO("using %s", file);
            return nullptr;
        }
        dlclose(h);
        tried += tried.empty() ? "" : "; ";
        tried += std::string(file) + " has no " + missing;
    }
    std::snprintf(why, sizeof why, "librga not found (tried librga.so.2, librga.so): %s",
                  tried.c_str());
    return why;
}
} // namespace rga

namespace {

constexpr int IN_MIN_W = 68, MIN_H = 2; /* RGA3 smallest input and output */
constexpr int IN_MAX = 8176, OUT_MAX = 8128;
constexpr uint32_t MAX_PITCH = 32768; /* bytes */
constexpr int CORES = IM_SCHEDULER_RGA3_CORE0 | IM_SCHEDULER_RGA3_CORE1;
constexpr long DMABUF_MAGIC = 0x444d4142;
constexpr size_t SRC_CACHE = 32, DST_CACHE = 16;
constexpr uint64_t MAX_AGE = 64; /* source changes an unused import is kept */
/* in order; the system heap is not used: it may hand out pages above 4 GB */
const char *const SCRATCH_HEAPS[] = { "/dev/dma_heap/system-dma32", "/dev/dma_heap/cma",
                                      "/dev/dma_heap/linux,cma" };

struct BufId {
    dev_t dev;
    ino_t ino;

    bool operator==(const BufId &o) const noexcept { return dev == o.dev && ino == o.ino; }
};

/* a dmabuf imported whole (h 0: not importable, e.g. a memfd model input) */
struct Import {
    BufId id;
    uint64_t size;
    rga_buffer_handle_t h;
    uint64_t used;
};

/* the frame as the RGA3 reads it: one dmabuf, Y at 0, UV after hstride rows */
struct Layout {
    BufId id;
    uint32_t stride, hstride;
};

struct Plan {
    dxs_recti_t r, lb;
};

} // namespace

struct dxs_pre {
    dxs_pre_cfg_t cfg;
    uint32_t kind;
    std::vector<Import> src, dst;
    int scratch_fd;
    uint8_t *scratch_map;
    size_t scratch_size;
    rga_buffer_handle_t scratch_h;
    uint64_t tick;
    BufId last;
};

G_GNUC_PRINTF(3, 4) static int fail(char *msg, int st, const char *fmt, ...) noexcept
{
    if (!msg)
        return st;
    const int n = std::snprintf(msg, DXS_MSG_LEN, "rga: ");
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg + n, DXS_MSG_LEN - n, fmt, ap);
    va_end(ap);
    return st;
}

static bool buf_id(int fd, BufId &id) noexcept
{
    struct stat st;
    if (fstat(fd, &st) != 0)
        return false;
    id = { st.st_dev, st.st_ino };
    return true;
}

static bool is_dmabuf(int fd) noexcept
{
    struct statfs s;
    return fstatfs(fd, &s) == 0 && static_cast<long>(s.f_type) == DMABUF_MAGIC;
}

static uint64_t fd_size(int fd) noexcept
{
    const off_t n = lseek(fd, 0, SEEK_END);
    return n > 0 ? static_cast<uint64_t>(n) : 0;
}

static void dbuf_sync(int fd, uint64_t flags) noexcept
{
    dma_buf_sync s = {};
    s.flags = flags;
    while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &s) < 0 && (errno == EINTR || errno == EAGAIN)) {
    }
}

/* librga YUV -> RGB mode, 0: not on the RGA3 */
static int csc_mode(const dxs_src_frame_t *f) noexcept
{
    if (f->matrix == DXS_MATRIX_BT601)
        return f->full_range ? IM_YUV_TO_RGB_BT601_FULL : IM_YUV_TO_RGB_BT601_LIMIT;
    if (f->matrix == DXS_MATRIX_BT709 && !f->full_range)
        return IM_YUV_TO_RGB_BT709_LIMIT;
    return 0;
}

static int align16(int v) noexcept
{
    return (v + 15) & ~15;
}

static bool scale_ok(int sw, int sh, int dw, int dh) noexcept
{
    return dw * 8 >= sw && sw * 8 >= dw && dh * 8 >= sh && sh * 8 >= dh;
}

/* RGA3 reduces by averaging with the step (s-1)/(d-1): k-1 source px off the centre grid by the
 * far edge. Reading k-1 fewer px (rounded to even) makes the step s/d; enlarging is untouched. */
static int read_len(int s, int d) noexcept
{
    return s > d ? s - 2 * (s / (2 * d)) : s;
}

/* the rect read (even origin and size) and where it lands; RGA3 limits checked */
static int plan(const dxs_src_frame_t *f, const dxs_recti_t *crop, const dxs_pre_cfg_t *c,
                Plan &p, char *msg) noexcept
{
    p.r = dxs_pre_crop(f, crop, c, 1);
    if (p.r.w <= 0 || p.r.h <= 0)
        return fail(msg, DXS_ERR_FORMAT, "empty crop");
    p.r.w += p.r.w & 1;
    p.r.h += p.r.h & 1;
    p.lb = dxs_letterbox_rect(static_cast<int>(c->width), static_cast<int>(c->height), p.r.w,
                              p.r.h, c->keep_ratio != 0);
    if (p.r.w < IN_MIN_W || p.r.h < MIN_H)
        return fail(msg, DXS_ERR_FORMAT, "crop %dx%d below the RGA3 input minimum %dx%d", p.r.w,
                    p.r.h, IN_MIN_W, MIN_H);
    if (p.lb.w < IN_MIN_W || p.lb.h < MIN_H)
        return fail(msg, DXS_ERR_FORMAT, "crop %dx%d lands as %dx%d, below the RGA3 output "
                    "minimum %dx%d", p.r.w, p.r.h, p.lb.w, p.lb.h, IN_MIN_W, MIN_H);
    if (!scale_ok(p.r.w, p.r.h, p.lb.w, p.lb.h))
        return fail(msg, DXS_ERR_FORMAT, "crop %dx%d -> %dx%d is beyond the RGA3 scale 1/8 .. 8",
                    p.r.w, p.r.h, p.lb.w, p.lb.h);
    return DXS_OK;
}

static int check_cfg(const dxs_pre_cfg_t *cfg, uint32_t kind, char *msg) noexcept
{
    if (kind != DXS_IN_FD && kind != DXS_IN_ADDR && kind != DXS_OUT_FRAME)
        return fail(msg, DXS_ERR_FORMAT, "unsupported destination kind %u", kind);
    if (cfg->width < static_cast<uint32_t>(IN_MIN_W) || cfg->width > static_cast<uint32_t>(OUT_MAX) ||
        cfg->height < static_cast<uint32_t>(MIN_H) || cfg->height > static_cast<uint32_t>(OUT_MAX))
        return fail(msg, DXS_ERR_FORMAT, "model input %ux%u outside the RGA3 output %dx%d .. %d",
                    cfg->width, cfg->height, IN_MIN_W, MIN_H, OUT_MAX);
    if (kind == DXS_OUT_FRAME && !dxs_pre_video_cfg(cfg))
        return fail(msg, DXS_ERR_FORMAT, "invalid video configuration");
    if (kind == DXS_OUT_FRAME && !dxs_pre_packed(cfg->color)) {
        if (cfg->color != DXS_COLOR_NV12 || ((cfg->width | cfg->height) & 1))
            return fail(msg, DXS_ERR_FORMAT, "RGA frame output needs even NV12 without padding");
        return DXS_OK;
    }
    if (cfg->row_stride < cfg->width * 3)
        return fail(msg, DXS_ERR_FORMAT, "model input row stride %u below width * 3 (%u)",
                    cfg->row_stride, cfg->width * 3);
    const uint64_t need = static_cast<uint64_t>(cfg->height - 1) * cfg->row_stride + cfg->width * 3;
    if (cfg->size && cfg->size < need)
        return fail(msg, DXS_ERR_FORMAT, "model input size %llu below %llu",
                    static_cast<unsigned long long>(cfg->size), static_cast<unsigned long long>(need));
    const dxs_model_info_t *m = static_cast<const dxs_model_info_t *>(cfg->model);
    if (m && (m->num_inputs != 1 || m->inputs[0].dtype != DXS_DTYPE_U8 ||
              m->inputs[0].rank != 4 || m->inputs[0].dims[3] != 3))
        return fail(msg, DXS_ERR_FORMAT, "model input is not NHWC uint8 with 3 channels");
    return DXS_OK;
}

/* format, memory and colorimetry: what the caps tell */
static int check_kind(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, char *msg) noexcept
{
    if (f->format != DXS_PIX_NV12)
        return fail(msg, DXS_ERR_FORMAT, "reads NV12 only (RGA3 reads semi-planar), not format %u",
                    f->format);
    if (f->mem == DXS_MEM_DMABUF) {
        if (f->modifier)
            return fail(msg, DXS_ERR_FORMAT, "reads linear dmabufs only, not modifier 0x%016llx",
                        static_cast<unsigned long long>(f->modifier));
    } else if (f->mem == DXS_MEM_CPU) {
        if (cfg->secondary)
            return fail(msg, DXS_ERR_FORMAT,
                        "system memory object crops are faster on the CPU (libyuv)");
    } else {
        return fail(msg, DXS_ERR_FORMAT, "reads dmabuf frames only, not memory kind %u", f->mem);
    }
    if (cfg->color != DXS_COLOR_NV12 && !csc_mode(f))
        return fail(msg, DXS_ERR_FORMAT, "no RGA3 YUV -> RGB mode for matrix %u %s range",
                    f->matrix, f->full_range ? "full" : "limited");
    if ((f->width || f->height) &&
        (f->width < static_cast<uint32_t>(IN_MIN_W) || f->height < static_cast<uint32_t>(MIN_H) ||
         f->width > static_cast<uint32_t>(IN_MAX) || f->height > static_cast<uint32_t>(IN_MAX) ||
         (f->width | f->height) & 1))
        return fail(msg, DXS_ERR_FORMAT, "frame %ux%u outside the RGA3 input (even, %dx%d .. %d)",
                    f->width, f->height, IN_MIN_W, MIN_H, IN_MAX);
    return DXS_OK;
}

static bool has_layout(const dxs_src_frame_t *f) noexcept
{
    return f->fd[0] >= 0 || f->fd[1] >= 0 || f->data[0];
}

/* the plane layout (arithmetic and fstat only) */
static int check_layout(const dxs_src_frame_t *f, Layout &l, char *msg) noexcept
{
    if (f->fd[0] < 0 || f->fd[1] < 0)
        return fail(msg, DXS_ERR_FORMAT, "frame planes are not dmabufs");
    const uint32_t s = f->stride[0];
    if (s != f->stride[1] || s % 16 || s < f->width || s > MAX_PITCH)
        return fail(msg, DXS_ERR_FORMAT, "plane strides %u / %u: must be equal, a multiple of 16 "
                    "and %u .. %u", f->stride[0], f->stride[1], f->width, MAX_PITCH);
    if (f->offset[0] != 0 || f->offset[1] % s)
        return fail(msg, DXS_ERR_FORMAT, "plane offsets %llu / %llu: Y at 0, UV at a row start",
                    static_cast<unsigned long long>(f->offset[0]),
                    static_cast<unsigned long long>(f->offset[1]));
    const uint64_t hs = f->offset[1] / s;
    if (hs < f->height || hs & 1 || hs > static_cast<uint64_t>(IN_MAX))
        return fail(msg, DXS_ERR_FORMAT, "UV plane after %llu rows: must be even and %u .. %d",
                    static_cast<unsigned long long>(hs), f->height, IN_MAX);
    l.stride = s;
    l.hstride = static_cast<uint32_t>(hs);
    BufId other;
    if (!buf_id(f->fd[0], l.id) || !buf_id(f->fd[1], other))
        return fail(msg, DXS_ERR_FORMAT, "frame fds are not valid");
    if (!(l.id == other))
        return fail(msg, DXS_ERR_FORMAT, "Y and UV planes are in different dmabufs");
    return DXS_OK;
}

/* the dmabuf holds the frame (fstatfs / lseek: on import) */
static int check_buffer(const dxs_src_frame_t *f, const Layout &l, uint64_t &size,
                        char *msg) noexcept
{
    if (!is_dmabuf(f->fd[0]))
        return fail(msg, DXS_ERR_FORMAT, "frame fd %d is not a dmabuf", f->fd[0]);
    size = fd_size(f->fd[0]);
    const uint64_t need = static_cast<uint64_t>(l.stride) * l.hstride * 3 / 2;
    if (size < need)
        return fail(msg, DXS_ERR_FORMAT, "frame dmabuf %llu bytes, the layout needs %llu",
                    static_cast<unsigned long long>(size), static_cast<unsigned long long>(need));
    if (size > 0x7fffffffu)
        return fail(msg, DXS_ERR_FORMAT, "frame dmabuf larger than 2 GB");
    return DXS_OK;
}

static int check_frame(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, char *msg) noexcept
{
    int st = check_kind(f, cfg, msg);
    if (st || !has_layout(f))
        return st;
    Layout l;
    uint64_t size;
    if ((st = check_layout(f, l, msg)) || (st = check_buffer(f, l, size, msg)))
        return st;
    if (!cfg->secondary) {
        Plan p;
        return plan(f, nullptr, cfg, p, msg);
    }
    return DXS_OK;
}

static void drop(std::vector<Import> &v, size_t i) noexcept
{
    if (v[i].h)
        rga::releasebuffer_handle(v[i].h);
    v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
}

static void drop_all(std::vector<Import> &v) noexcept
{
    while (!v.empty())
        drop(v, v.size() - 1);
}

/* forget imports not used for MAX_AGE source changes (pools that were freed) */
static void age_out(dxs_pre *p) noexcept
{
    for (std::vector<Import> *v : { &p->src, &p->dst })
        for (size_t i = v->size(); i-- > 0;)
            if (p->tick - (*v)[i].used > MAX_AGE)
                drop(*v, i);
}

static Import *remember(std::vector<Import> &v, size_t max, const Import &e) noexcept
{
    if (v.size() >= max) {
        size_t lru = 0;
        for (size_t i = 1; i < v.size(); i++)
            if (v[i].used < v[lru].used)
                lru = i;
        drop(v, lru);
    }
    try {
        v.push_back(e);
    } catch (...) {
        if (e.h)
            rga::releasebuffer_handle(e.h);
        return nullptr;
    }
    return &v.back();
}

static Import *find(std::vector<Import> &v, const BufId &id, uint64_t tick) noexcept
{
    for (Import &e : v)
        if (e.id == id) {
            e.used = tick;
            return &e;
        }
    return nullptr;
}

static rga_buffer_handle_t import_fd(int fd, uint64_t size) noexcept
{
    try {
        return rga::importbuffer_fd(fd, static_cast<int>(size));
    } catch (...) {
        return 0;
    }
}

/* the frame's dmabuf, imported (cached) */
static int source(dxs_pre *p, const dxs_src_frame_t *f, const Layout &l, Import *&out,
                  char *msg) noexcept
{
    if (!(l.id == p->last)) {
        p->last = l.id;
        p->tick++;
        age_out(p);
    }
    const uint64_t need = static_cast<uint64_t>(l.stride) * l.hstride * 3 / 2;
    if ((out = find(p->src, l.id, p->tick))) {
        if (out->size < need)
            return fail(msg, DXS_ERR_FORMAT, "frame dmabuf %llu bytes, the layout needs %llu",
                        static_cast<unsigned long long>(out->size),
                        static_cast<unsigned long long>(need));
        return DXS_OK;
    }
    Import e = { l.id, 0, 0, p->tick };
    int st = check_buffer(f, l, e.size, msg);
    if (st)
        return st;
    if (!(e.h = import_fd(f->fd[0], e.size)))
        return fail(msg, DXS_ERR_FORMAT, "frame dmabuf fd %d does not import", f->fd[0]);
    if (!(out = remember(p->src, SRC_CACHE, e)))
        return fail(msg, DXS_ERR_NO_MEMORY, "out of memory");
    GST_DEBUG_OBJECT(p->cfg.log, "import frame fd=%d %" G_GUINT64_FORMAT " bytes cached=%zu",
                     f->fd[0], e.size, p->src.size());
    return DXS_OK;
}

/* the model input dmabuf (cached; h 0 when it is not a dmabuf) */
static Import *target(dxs_pre *p, int fd) noexcept
{
    BufId id;
    if (!buf_id(fd, id))
        return nullptr;
    Import *t = find(p->dst, id, p->tick);
    if (t)
        return t;
    Import e = { id, fd_size(fd), 0, p->tick };
    if (is_dmabuf(fd) && e.size && e.size <= 0x7fffffffu)
        e.h = import_fd(fd, e.size);
    GST_DEBUG_OBJECT(p->cfg.log, "import target fd=%d %" G_GUINT64_FORMAT " bytes direct=%d", fd,
                     e.size, e.h != 0);
    return remember(p->dst, DST_CACHE, e);
}

static void scratch_free(dxs_pre *p) noexcept
{
    if (p->scratch_h)
        rga::releasebuffer_handle(p->scratch_h);
    if (p->scratch_map)
        munmap(p->scratch_map, p->scratch_size);
    if (p->scratch_fd >= 0)
        close(p->scratch_fd);
    p->scratch_h = 0;
    p->scratch_map = nullptr;
    p->scratch_fd = -1;
}

/* Aligned RGB or NV12 scratch below 4 GB. */
static int scratch_alloc(dxs_pre *p, char *msg) noexcept
{
    const long page = sysconf(_SC_PAGESIZE);
    const size_t pg = page > 0 ? static_cast<size_t>(page) : 4096;
    const size_t pixels = static_cast<size_t>(align16(static_cast<int>(p->cfg.width))) * p->cfg.height;
    const size_t bytes = p->cfg.color == DXS_COLOR_NV12 ? pixels * 3 / 2 : pixels * 3;
    p->scratch_size = (bytes + pg - 1) / pg * pg;
    const char *name = nullptr;
    int err = ENOENT;
    dma_heap_allocation_data d = {};
    for (const char *h : SCRATCH_HEAPS) {
        const int heap = open(h, O_RDWR | O_CLOEXEC);
        if (heap < 0)
            continue;
        d = {};
        d.len = p->scratch_size;
        d.fd_flags = O_RDWR | O_CLOEXEC;
        const int rc = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &d);
        err = errno;
        close(heap);
        name = h;
        if (rc == 0)
            break;
        name = nullptr;
        GST_DEBUG_OBJECT(p->cfg.log, "scratch %zu bytes from %s: %s", p->scratch_size, h,
                         std::strerror(err));
    }
    if (!name)
        return fail(msg, err == ENOENT ? DXS_ERR_DEVICE : DXS_ERR_NO_MEMORY,
                    "no scratch dmabuf of %zu bytes from %s, %s or %s: %s", p->scratch_size,
                    SCRATCH_HEAPS[0], SCRATCH_HEAPS[1], SCRATCH_HEAPS[2],
                    std::strerror(err));
    GST_DEBUG_OBJECT(p->cfg.log, "scratch %zu bytes from %s", p->scratch_size, name);
    p->scratch_fd = static_cast<int>(d.fd);
    void *m = mmap(nullptr, p->scratch_size, PROT_READ | PROT_WRITE, MAP_SHARED, p->scratch_fd, 0);
    if (m == MAP_FAILED) {
        const int e = errno;
        scratch_free(p);
        return fail(msg, DXS_ERR_NO_MEMORY, "scratch mmap: %s", std::strerror(e));
    }
    p->scratch_map = static_cast<uint8_t *>(m);
    if (!(p->scratch_h = import_fd(p->scratch_fd, p->scratch_size))) {
        scratch_free(p);
        return fail(msg, DXS_ERR_DEVICE, "scratch dmabuf does not import");
    }
    return DXS_OK;
}

static void free_pre(dxs_pre *p) noexcept
{
    drop_all(p->src);
    drop_all(p->dst);
    scratch_free(p);
    delete p;
}

/* the pad value around lb, rows of width * 3 bytes */
static void fill_bands(uint8_t *base, const dxs_pre_cfg_t *c, const dxs_recti_t &lb) noexcept
{
    const int pad = static_cast<int>(c->pad_value & 0xff);
    const size_t row = static_cast<size_t>(c->width) * 3;
    for (int y = 0; y < static_cast<int>(c->height); y++) {
        uint8_t *d = base + static_cast<size_t>(y) * c->row_stride;
        if (y < lb.y || y >= lb.y + lb.h) {
            std::memset(d, pad, row);
            continue;
        }
        std::memset(d, pad, static_cast<size_t>(lb.x) * 3);
        const size_t right = static_cast<size_t>(lb.x + lb.w) * 3;
        std::memset(d + right, pad, row - right);
    }
}

static bool letterboxed(const dxs_pre_cfg_t *c, const dxs_recti_t &lb) noexcept
{
    return lb.x || lb.y || lb.w != static_cast<int>(c->width) || lb.h != static_cast<int>(c->height);
}

/* one RGA3 job, checked first */
static int job(const rga_buffer_t &s, const rga_buffer_t &d, const im_rect &sr, const im_rect &dr,
               char *msg) noexcept
{
    rga_buffer_t pat;
    std::memset(&pat, 0, sizeof pat);
    im_rect pr;
    std::memset(&pr, 0, sizeof pr);
    try {
        IM_STATUS st = rga::imcheck_t(s, d, pat, sr, dr, pr, 0);
        if (st != IM_STATUS_NOERROR && st != IM_STATUS_SUCCESS)
            return fail(msg, DXS_ERR_FORMAT, "imcheck: %s", rga::imStrError_t(st));
        rga::imconfig(IM_CONFIG_SCHEDULER_CORE, CORES);
        im_opt_t opt = im_opt_t(); /* zeroed, version from its member initializer */
        opt.core = CORES;
        st = rga::improcess(s, d, pat, sr, dr, pr, -1, nullptr, &opt, IM_SYNC);
        if (st != IM_STATUS_SUCCESS && st != IM_STATUS_NOERROR)
            return fail(msg, DXS_ERR_FAILED, "job: %s", rga::imStrError_t(st));
    } catch (...) {
        return fail(msg, DXS_ERR_FAILED, "librga threw an exception");
    }
    return DXS_OK;
}

static int rga_available(uint32_t secondary, char msg[DXS_MSG_LEN]) noexcept
{
    (void)secondary;
    if (access("/dev/rga", R_OK | W_OK) != 0)
        return fail(msg, errno == ENOENT ? DXS_ERR_NOT_FOUND : DXS_ERR_DEVICE, "/dev/rga: %s",
                    std::strerror(errno));
    /* librga querystring fills a shared buffer: query once (parallel probes read garbage) */
    static const std::string v = [] {
        try {
            const char *s = rga::querystring(RGA_VERSION);
            return std::string(s ? s : "");
        } catch (...) {
            return std::string();
        }
    }();
    if (v.find("RGA_3") == std::string::npos)
        return fail(msg, DXS_ERR_DEVICE, "no RGA3 core (%s)",
                    v.empty() ? "librga version unknown" : v.c_str());
    return DXS_OK;
}

static int rga_probe(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                     char msg[DXS_MSG_LEN]) noexcept
{
    int st = check_cfg(cfg, kind, msg);
    if (!st)
        st = check_frame(f, cfg, msg);
    GST_DEBUG_OBJECT(cfg->log, "probe kind=%u %ux%u format=%u mem=%u: %s", kind, f->width,
                     f->height, f->format, f->mem, st ? msg : "taken");
    return st;
}

static int rga_create(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                      dxs_pre_t **out, dxs_path_spec_t *spec, char msg[DXS_MSG_LEN]) noexcept
{
    (void)spec;
    *out = nullptr;
    int st = check_cfg(cfg, kind, msg);
    if (!st)
        st = check_frame(f, cfg, msg);
    if (!st)
        st = rga_available(cfg->secondary, msg);
    if (st)
        return st;
    dxs_pre *p = new (std::nothrow) dxs_pre();
    if (!p)
        return fail(msg, DXS_ERR_NO_MEMORY, "out of memory");
    p->cfg = *cfg;
    p->cfg.model = nullptr;
    p->cfg.library = p->cfg.config = nullptr;
    p->kind = kind;
    p->scratch_fd = -1;
    /* Only a compatible tensor fd bypasses scratch. */
    if (kind != DXS_IN_FD)
        st = scratch_alloc(p, msg);
    if (!st && has_layout(f)) {
        Layout l;
        Import *e;
        if (!(st = check_layout(f, l, msg)))
            st = source(p, f, l, e, msg);
    }
    if (st) {
        free_pre(p);
        return st;
    }
    GST_DEBUG_OBJECT(cfg->log, "create kind=%u %ux%u format=%u mem=%u to %ux%u", kind, f->width,
                     f->height, f->format, f->mem, cfg->width, cfg->height);
    *out = p;
    return DXS_OK;
}

static int rga_run(dxs_pre_t *pre, const dxs_src_frame_t *f, const dxs_recti_t *crop,
                   const dxs_pre_target_t *tgt, const dxs_in_buf_t *dst, dxs_placement_t *pl,
                   char msg[DXS_MSG_LEN]) noexcept
{
    (void)tgt;
    dxs_pre *p = pre;
    const dxs_pre_cfg_t *c = &p->cfg;
    const bool nv12 = p->kind == DXS_OUT_FRAME && c->color == DXS_COLOR_NV12;
    if (p->kind == DXS_OUT_FRAME && (crop || !dxs_pre_frame_ok(dst, c->color, c->width, c->height, c->row_stride)))
        return fail(msg, DXS_ERR_INVALID, "invalid video destination or crop");
    const uint64_t need = nv12 ? 0 : static_cast<uint64_t>(c->height - 1) * c->row_stride + c->width * 3;
    if (!dst || (p->kind == DXS_IN_FD ? dst->fd < 0 : !dst->data) || (dst->size && dst->size < need))
        return fail(msg, DXS_ERR_INVALID, "input buffer missing or smaller than the model input");
    int st = check_kind(f, c, msg);
    if (st)
        return st;
    Layout l;
    if ((st = check_layout(f, l, msg)))
        return st;
    Plan pn;
    if ((st = plan(f, crop, c, pn, msg)))
        return st;
    /* first: source() ages the caches out (the pointers below stay valid) */
    Import *s;
    if ((st = source(p, f, l, s, msg)))
        return st;

    Import *t = nullptr;
    bool direct = false;
    uint64_t row0 = 0;
    if (p->kind == DXS_IN_FD) {
        if (!(t = target(p, dst->fd)))
            return fail(msg, DXS_ERR_INVALID, "input buffer fd %d is not valid", dst->fd);
        if (t->size && dst->offset + need > t->size)
            return fail(msg, DXS_ERR_INVALID, "input buffer fd %d offset %llu: the model input "
                        "ends past its %llu bytes", dst->fd,
                        static_cast<unsigned long long>(dst->offset),
                        static_cast<unsigned long long>(t->size));
        row0 = dst->offset / c->row_stride;
        direct = t->h && c->row_stride % 3 == 0 && c->row_stride / 3 % 16 == 0 &&
                 c->row_stride <= MAX_PITCH && dst->offset % c->row_stride == 0 &&
                 row0 + c->height <= static_cast<uint64_t>(OUT_MAX) &&
                 dst->offset + static_cast<uint64_t>(c->height) * c->row_stride <= t->size;
    }
    const bool bands = letterboxed(c, pn.lb);
    if (!dst->data && (!direct || bands))
        return fail(msg, DXS_ERR_INVALID, "input buffer has no CPU address for the %s",
                    direct ? "letterbox bands" : "scratch copy");
    if (!direct && !p->scratch_h && (st = scratch_alloc(p, msg)))
        return st;

    const int fmt = nv12 ? RK_FORMAT_YCbCr_420_SP
                         : c->color == DXS_COLOR_BGR ? RK_FORMAT_BGR_888 : RK_FORMAT_RGB_888;
    rga_buffer_t sb = rga::wrapbuffer_handle_t(s->h, static_cast<int>(f->width),
                                          static_cast<int>(f->height), static_cast<int>(l.stride),
                                          static_cast<int>(l.hstride), RK_FORMAT_YCbCr_420_SP);
    const im_rect sr = { pn.r.x, pn.r.y, read_len(pn.r.w, pn.lb.w), read_len(pn.r.h, pn.lb.h) };
    rga_buffer_t db;
    im_rect dr;
    uint8_t *out = static_cast<uint8_t *>(dst->data);
    if (direct) {
        const int rows = static_cast<int>(row0 + c->height);
        db = rga::wrapbuffer_handle_t(t->h, static_cast<int>(c->width), rows,
                                 static_cast<int>(c->row_stride / 3), rows, fmt);
        dr = { pn.lb.x, static_cast<int>(row0) + pn.lb.y, pn.lb.w, pn.lb.h };
        if (bands) {
            /* before the job: no dirty CPU line over the RGA's rows afterwards */
            dbuf_sync(dst->fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
            fill_bands(out, c, pn.lb);
            dbuf_sync(dst->fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        }
    } else {
        db = rga::wrapbuffer_handle_t(p->scratch_h, pn.lb.w, pn.lb.h, align16(pn.lb.w), pn.lb.h, fmt);
        dr = { 0, 0, pn.lb.w, pn.lb.h };
    }
    if (!nv12)
        db.color_space_mode = csc_mode(f);
    GST_TRACE_OBJECT(c->log, "run %ux%u crop %d,%d %dx%d direct=%d bands=%d", f->width,
                     f->height, pn.r.x, pn.r.y, pn.r.w, pn.r.h, direct, bands);
    if ((st = job(sb, db, sr, dr, msg)))
        return st;
    if (nv12) {
        auto *d = static_cast<dxs_dst_frame_t *>(dst->slot);
        const size_t pitch = align16(pn.lb.w);
        dbuf_sync(p->scratch_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        for (int i = 0; i < 2; ++i) {
            const auto *src = p->scratch_map + i * pitch * c->height;
            for (uint32_t y = 0; y < (c->height >> i); ++y)
                std::memcpy(d->data[i] + size_t(y) * d->stride[i], src + y * pitch, c->width);
        }
        dbuf_sync(p->scratch_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    } else if (!direct) {
        const bool sync_dst = p->kind == DXS_IN_FD && t && t->h;
        dbuf_sync(p->scratch_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        if (sync_dst)
            dbuf_sync(dst->fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
        if (bands)
            fill_bands(out, c, pn.lb);
        const size_t pitch = static_cast<size_t>(align16(pn.lb.w)) * 3;
        const size_t row = static_cast<size_t>(pn.lb.w) * 3;
        for (int y = 0; y < pn.lb.h; y++)
            std::memcpy(out + static_cast<size_t>(pn.lb.y + y) * c->row_stride +
                            static_cast<size_t>(pn.lb.x) * 3,
                        p->scratch_map + static_cast<size_t>(y) * pitch, row);
        if (sync_dst)
            dbuf_sync(dst->fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        dbuf_sync(p->scratch_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    }
    if (pl)
        *pl = { pn.r, pn.lb };
    return DXS_OK;
}

static void rga_destroy(dxs_pre_t *pre) noexcept
{
    if (!pre)
        return;
    GST_DEBUG_OBJECT(pre->cfg.log, "destroy sources=%zu targets=%zu", pre->src.size(),
                     pre->dst.size());
    free_pre(pre);
}

static const dxs_preprocess_ops_t rga_pre_ops = {
    "rga",
    DXS_MEM_BIT(DXS_MEM_DMABUF) | DXS_MEM_BIT(DXS_MEM_CPU),
    DXS_IN_BIT(DXS_IN_FD) | DXS_IN_BIT(DXS_IN_ADDR) | DXS_IN_BIT(DXS_OUT_FRAME),
    rga_available,
    rga_probe,
    rga_create,
    rga_run,
    rga_destroy,
};

static const dxs_module_info_t info = { DXS_MODULE_ABI, "rga", DXS_OPS_NONE, nullptr, &rga_pre_ops, nullptr };

/* GModule calls this on open: a non-NULL return fails the load with that text */
extern "C" G_MODULE_EXPORT const gchar *g_module_check_init(GModule *) noexcept
{
    GST_DEBUG_CATEGORY_INIT(dxs_rga_debug, "dxs-rga", 0, "DX-Stream RGA preprocess module");
    return rga::load();
}

extern "C" G_MODULE_EXPORT const dxs_module_info_t *dxs_module_entry(void) noexcept
{
    return &info;
}
