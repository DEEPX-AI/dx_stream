#include "gles_egl.h"
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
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

namespace gles {

namespace {

struct Disp {
    int refs = 0;
    int fd = -1;
    gbm_device *gbm = nullptr;
    EGLDisplay dpy = EGL_NO_DISPLAY;
    std::string node;
};

std::mutex disp_lock;
Disp disp;

void close_node(Disp &d) noexcept
{
    if (d.dpy != EGL_NO_DISPLAY)
        eglTerminate(d.dpy);
    if (d.gbm)
        gbm_device_destroy(d.gbm);
    if (d.fd >= 0)
        close(d.fd);
    d.dpy = EGL_NO_DISPLAY;
    d.gbm = nullptr;
    d.fd = -1;
}

bool open_node(const std::string &node, Disp &d, std::string &why) noexcept
{
    d.fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (d.fd < 0) {
        why = node + ": " + std::strerror(errno);
        return false;
    }
    d.gbm = gbm_create_device(d.fd);
    if (!d.gbm) {
        why = node + ": gbm_create_device failed";
        close_node(d);
        return false;
    }
    const char *cext = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    auto get_display = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (get_display &&
        (has_ext(cext, "EGL_KHR_platform_gbm") || has_ext(cext, "EGL_MESA_platform_gbm")))
        d.dpy = get_display(EGL_PLATFORM_GBM_KHR, d.gbm, nullptr);
    EGLint major = 0, minor = 0;
    if (d.dpy == EGL_NO_DISPLAY || !eglInitialize(d.dpy, &major, &minor)) {
        char e[16];
        std::snprintf(e, sizeof e, "0x%x", eglGetError());
        why = node + ": no EGL display on GBM (EGL error " + e + ")";
        d.dpy = EGL_NO_DISPLAY;
        close_node(d);
        return false;
    }
    const char *ext = eglQueryString(d.dpy, EGL_EXTENSIONS);
    for (const char *e : { "EGL_KHR_image_base", "EGL_EXT_image_dma_buf_import",
                           "EGL_KHR_surfaceless_context" })
        if (!has_ext(ext, e)) {
            why = node + ": EGL lacks " + e;
            close_node(d);
            return false;
        }
    d.node = node;
    return true;
}

/* streaming threads must not keep EGL thread state: freed when a pooled thread exits, it races
 * libEGL's teardown at process exit (B-44: heap corruption) */
void release_thread() noexcept
{
    if (eglGetCurrentContext() == EGL_NO_CONTEXT)
        eglReleaseThread();
}

const char *const NO_NODE = "no render node in /dev/dri";

Caps probe_caps() noexcept
{
    Caps c;
    std::string why;
    EGLDisplay dpy = display_ref(why);
    if (dpy == EGL_NO_DISPLAY) {
        c.why = why;
        c.absent = why == NO_NODE;
        return c;
    }
    {
        std::lock_guard<std::mutex> lock(disp_lock);
        c.node = disp.node;
    }
    const char *ext = eglQueryString(dpy, EGL_EXTENSIONS);
    c.modifiers = has_ext(ext, "EGL_EXT_image_dma_buf_import_modifiers");
    auto query_formats = reinterpret_cast<PFNEGLQUERYDMABUFFORMATSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufFormatsEXT"));
    auto query_mods = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    if (c.modifiers && query_formats && query_mods) {
        EGLint n = 0;
        query_formats(dpy, 0, nullptr, &n);
        std::vector<EGLint> fmts(static_cast<size_t>(std::max(n, 0)));
        if (n > 0)
            query_formats(dpy, n, fmts.data(), &n);
        const struct {
            uint32_t fourcc;
            std::vector<uint64_t> *list;
        } want[] = { { FOURCC_NV12, &c.nv12 }, { FOURCC_YUV420, &c.yuv420 } };
        for (const auto &w : want) {
            const EGLint fcc = static_cast<EGLint>(w.fourcc);
            if (std::find(fmts.begin(), fmts.end(), fcc) == fmts.end())
                continue;
            EGLint m = 0;
            query_mods(dpy, fcc, 0, nullptr, nullptr, &m);
            std::vector<EGLuint64KHR> mods(static_cast<size_t>(std::max(m, 0)));
            if (m > 0)
                query_mods(dpy, fcc, m, mods.data(), nullptr, &m);
            /* a listed format without modifiers takes implicit (linear) layouts */
            if (mods.empty())
                mods.push_back(MOD_LINEAR);
            w.list->assign(mods.begin(), mods.end());
        }
    } else {
        c.modifiers = false;
        c.nv12 = c.yuv420 = { MOD_LINEAR };
    }
    EGLContext ctx = context_create(dpy, why);
    if (ctx == EGL_NO_CONTEXT) {
        c.why = why;
    } else {
        {
            Current cur(dpy, ctx);
            if (!cur.ok()) {
                c.why = "eglMakeCurrent failed";
            } else {
                const char *gext = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
                const char *rend = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
                c.renderer = rend ? rend : "?";
                GLint tex = 0, vp[2] = { 0, 0 };
                glGetIntegerv(GL_MAX_TEXTURE_SIZE, &tex);
                glGetIntegerv(GL_MAX_VIEWPORT_DIMS, vp);
                c.max_tex = std::min({ tex, vp[0], vp[1] });
                for (const char *e : { "GL_OES_EGL_image", "GL_OES_EGL_image_external_essl3" })
                    if (!has_ext(gext, e) && c.why.empty())
                        c.why = c.renderer + ": GL lacks " + e;
                if (c.why.empty() && c.nv12.empty() && c.yuv420.empty())
                    c.why = c.renderer + ": no NV12 / YUV420 dmabuf import";
            }
        }
        eglDestroyContext(dpy, ctx);
    }
    const Procs &p = procs();
    if (c.why.empty() && (!p.create_image || !p.destroy_image || !p.image_target_texture))
        c.why = "EGL image entry points missing";
    c.ok = c.why.empty();
    display_unref();
    return c;
}

} // namespace

bool has_ext(const char *list, const char *ext) noexcept
{
    if (!list)
        return false;
    const size_t n = std::strlen(ext);
    for (const char *s = list; (s = std::strstr(s, ext)); s += n)
        if ((s == list || s[-1] == ' ') && (s[n] == ' ' || s[n] == '\0'))
            return true;
    return false;
}

bool Caps::importable(uint32_t fcc, uint64_t mod) const noexcept
{
    const std::vector<uint64_t> &v = fcc == FOURCC_NV12 ? nv12 : yuv420;
    if (fcc != FOURCC_NV12 && fcc != FOURCC_YUV420)
        return false;
    if (mod == MOD_INVALID)
        mod = MOD_LINEAR;
    return std::find(v.begin(), v.end(), mod) != v.end();
}

const Caps &caps() noexcept
{
    static const Caps c = probe_caps();
    return c;
}

const Procs &procs() noexcept
{
    static const Procs p = {
        reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR")),
        reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR")),
        reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES")),
    };
    return p;
}

EGLDisplay display_ref(std::string &why) noexcept
{
    std::lock_guard<std::mutex> lock(disp_lock);
    if (disp.refs > 0) {
        disp.refs++;
        return disp.dpy;
    }
    std::string tried; /* every node tried and why it failed */
    bool found = false;
    for (int i = 128; i < 192 && !found; i++) {
        std::string node = "/dev/dri/renderD" + std::to_string(i), w;
        if (access(node.c_str(), F_OK) != 0)
            continue;
        found = open_node(node, disp, w);
        if (!found)
            tried += (tried.empty() ? "" : "; ") + w;
    }
    if (!found) {
        why = tried.empty() ? NO_NODE : tried;
        return EGL_NO_DISPLAY;
    }
    disp.refs = 1;
    return disp.dpy;
}

void display_unref() noexcept
{
    {
        std::lock_guard<std::mutex> lock(disp_lock);
        if (disp.refs > 0 && --disp.refs == 0)
            close_node(disp);
    }
    release_thread();
}

EGLContext context_create(EGLDisplay dpy, std::string &why) noexcept
{
    const EGLenum api = eglQueryAPI();
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLConfig cfg = EGL_NO_CONFIG_KHR;
    if (!has_ext(eglQueryString(dpy, EGL_EXTENSIONS), "EGL_KHR_no_config_context")) {
        const EGLint want[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE,
                                EGL_DONT_CARE, EGL_NONE };
        EGLint n = 0;
        if (!eglChooseConfig(dpy, want, &cfg, 1, &n) || n < 1)
            cfg = EGL_NO_CONFIG_KHR;
    }
    const EGLint attrs[] = { EGL_CONTEXT_MAJOR_VERSION_KHR, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
    if (ctx == EGL_NO_CONTEXT) {
        char b[64];
        std::snprintf(b, sizeof b, "eglCreateContext(ES 3) failed 0x%x", eglGetError());
        why = b;
    }
    if (api == EGL_OPENGL_API || api == EGL_OPENVG_API)
        eglBindAPI(api);
    return ctx;
}

Current::Current(EGLDisplay dpy, EGLContext ctx) noexcept
    : dpy_(dpy), prev_dpy_(EGL_NO_DISPLAY), prev_ctx_(EGL_NO_CONTEXT),
      prev_draw_(EGL_NO_SURFACE), prev_read_(EGL_NO_SURFACE), prev_api_(eglQueryAPI())
{
    if (prev_api_ != EGL_OPENGL_ES_API)
        eglBindAPI(EGL_OPENGL_ES_API);
    prev_ctx_ = eglGetCurrentContext();
    if (prev_ctx_ == ctx) {
        ok_ = true;
        return;
    }
    if (prev_ctx_ != EGL_NO_CONTEXT) {
        prev_dpy_ = eglGetCurrentDisplay();
        prev_draw_ = eglGetCurrentSurface(EGL_DRAW);
        prev_read_ = eglGetCurrentSurface(EGL_READ);
    }
    ok_ = bound_ = eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx) == EGL_TRUE;
}

Current::~Current()
{
    if (bound_) {
        if (prev_ctx_ != EGL_NO_CONTEXT) {
            eglMakeCurrent(prev_dpy_, prev_draw_, prev_read_, prev_ctx_);
        } else {
            eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            release_thread();
        }
    }
    if (prev_api_ == EGL_OPENGL_API || prev_api_ == EGL_OPENVG_API)
        eglBindAPI(prev_api_);
}

EGLImageKHR import(EGLDisplay dpy, uint32_t fcc, uint32_t w, uint32_t h, uint32_t n,
                   const Plane *pl, uint64_t mod, EGLint matrix, bool full_range) noexcept
{
    static const EGLint fd_k[3] = { EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
                                    EGL_DMA_BUF_PLANE2_FD_EXT };
    static const EGLint off_k[3] = { EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
                                     EGL_DMA_BUF_PLANE2_OFFSET_EXT };
    static const EGLint pitch_k[3] = { EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
                                       EGL_DMA_BUF_PLANE2_PITCH_EXT };
    static const EGLint lo_k[3] = { EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
                                    EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
                                    EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT };
    static const EGLint hi_k[3] = { EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
                                    EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
                                    EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT };
    if (n < 1 || n > 3 || pl[0].offset > INT32_MAX)
        return EGL_NO_IMAGE_KHR;
    EGLint a[64];
    int i = 0;
    a[i++] = EGL_WIDTH;
    a[i++] = static_cast<EGLint>(w);
    a[i++] = EGL_HEIGHT;
    a[i++] = static_cast<EGLint>(h);
    a[i++] = EGL_LINUX_DRM_FOURCC_EXT;
    a[i++] = static_cast<EGLint>(fcc);
    for (uint32_t p = 0; p < n; p++) {
        if (pl[p].offset > INT32_MAX || pl[p].pitch > INT32_MAX)
            return EGL_NO_IMAGE_KHR;
        a[i++] = fd_k[p];
        a[i++] = pl[p].fd;
        a[i++] = off_k[p];
        a[i++] = static_cast<EGLint>(pl[p].offset);
        a[i++] = pitch_k[p];
        a[i++] = static_cast<EGLint>(pl[p].pitch);
        if (mod != MOD_INVALID) {
            a[i++] = lo_k[p];
            a[i++] = static_cast<EGLint>(mod & 0xffffffffu);
            a[i++] = hi_k[p];
            a[i++] = static_cast<EGLint>(mod >> 32);
        }
    }
    if (matrix) {
        a[i++] = EGL_YUV_COLOR_SPACE_HINT_EXT;
        a[i++] = matrix;
        a[i++] = EGL_SAMPLE_RANGE_HINT_EXT;
        a[i++] = full_range ? EGL_YUV_FULL_RANGE_EXT : EGL_YUV_NARROW_RANGE_EXT;
    }
    a[i++] = EGL_NONE;
    return procs().create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, a);
}

GLuint image_texture(GLenum target, EGLImageKHR img) noexcept
{
    while (glGetError() != GL_NO_ERROR) {
    }
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(target, t);
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    procs().image_target_texture(target, static_cast<GLeglImageOES>(img));
    if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &t);
        return 0;
    }
    return t;
}

bool scratch_alloc(Scratch &s, size_t size, std::string &why) noexcept
{
    const long page = sysconf(_SC_PAGESIZE);
    const size_t pg = page > 0 ? static_cast<size_t>(page) : 4096;
    s.size = (size + pg - 1) / pg * pg;
    int heap = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
    if (heap >= 0) {
        dma_heap_allocation_data d = {};
        d.len = s.size;
        d.fd_flags = O_RDWR | O_CLOEXEC;
        if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &d) == 0) {
            s.fd = static_cast<int>(d.fd);
            s.kind = "dma-heap";
        }
        close(heap);
    }
    if (s.fd < 0) {
        std::lock_guard<std::mutex> lock(disp_lock);
        if (!disp.gbm) {
            why = "no dma-heap and no GBM device";
            return false;
        }
        /* plain memory: 4096-byte rows, the render target is imported with its own pitch */
        const uint32_t rows = static_cast<uint32_t>((s.size + 4095) / 4096);
        s.bo = gbm_bo_create(disp.gbm, 1024, rows, GBM_FORMAT_ABGR8888,
                             GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
        if (!s.bo || (s.fd = gbm_bo_get_fd(s.bo)) < 0) {
            why = "scratch dmabuf: dma-heap and GBM allocation failed";
            scratch_free(s);
            return false;
        }
        s.kind = "gbm";
    }
    void *m = mmap(nullptr, s.size, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0);
    if (m == MAP_FAILED) {
        why = std::string("scratch dmabuf mmap: ") + std::strerror(errno);
        scratch_free(s);
        return false;
    }
    s.map = static_cast<uint8_t *>(m);
    return true;
}

void scratch_free(Scratch &s) noexcept
{
    if (s.map)
        munmap(s.map, s.size);
    if (s.fd >= 0)
        close(s.fd);
    if (s.bo)
        gbm_bo_destroy(s.bo);
    s = Scratch();
}

void cpu_read_sync(int fd, bool start) noexcept
{
    dma_buf_sync s = {};
    s.flags = (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | DMA_BUF_SYNC_READ;
    while (ioctl(fd, DMA_BUF_IOCTL_SYNC, &s) < 0 && (errno == EINTR || errno == EAGAIN)) {
    }
}

} // namespace gles
