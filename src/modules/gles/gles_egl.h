#pragma once
#ifndef EGL_NO_X11
#define EGL_NO_X11 1
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct gbm_bo;

namespace gles {

/* drm_fourcc.h values, so libdrm headers are not needed */
constexpr uint32_t fourcc(char a, char b, char c, char d) noexcept
{
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8 |
           static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16 |
           static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24;
}
constexpr uint32_t FOURCC_NV12 = fourcc('N', 'V', '1', '2');
constexpr uint32_t FOURCC_YUV420 = fourcc('Y', 'U', '1', '2');
constexpr uint32_t FOURCC_ABGR8888 = fourcc('A', 'B', '2', '4'); /* memory R, G, B, A */
constexpr uint64_t MOD_LINEAR = 0;
constexpr uint64_t MOD_INVALID = 0x00ffffffffffffffull; /* implicit layout */

/* What the GPU of this process can do, probed once (first available / probe). */
struct Caps {
    bool ok = false;
    std::string why;  /* !ok: reason */
    bool absent = false; /* !ok because there is no render node */
    std::string node; /* render node */
    std::string renderer;
    bool modifiers = false; /* EGL_EXT_image_dma_buf_import_modifiers */
    int max_tex = 0;
    /* importable modifiers per format; without the modifiers extension only linear */
    std::vector<uint64_t> nv12, yuv420;
    bool importable(uint32_t fourcc, uint64_t mod) const noexcept;
};
const Caps &caps() noexcept;

struct Procs {
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture;
};
const Procs &procs() noexcept;

/* The process-wide EGL display on a GBM render node, shared by all preprocessors (each has
 * its own context). Terminated when the last reference goes. */
EGLDisplay display_ref(std::string &why) noexcept;
void display_unref() noexcept;

/* ES 3 context without surface; EGL_NO_CONTEXT on failure */
EGLContext context_create(EGLDisplay dpy, std::string &why) noexcept;

/* Binds ctx (no surface) on this thread for the scope, then restores what was current. */
class Current {
public:
    Current(EGLDisplay dpy, EGLContext ctx) noexcept;
    ~Current();
    Current(const Current &) = delete;
    Current &operator=(const Current &) = delete;
    bool ok() const noexcept { return ok_; }

private:
    EGLDisplay dpy_, prev_dpy_;
    EGLContext prev_ctx_;
    EGLSurface prev_draw_, prev_read_;
    EGLenum prev_api_;
    bool ok_ = false, bound_ = false;
};

struct Plane {
    int fd;
    uint64_t offset;
    uint32_t pitch;
};

/* matrix: EGL_ITU_REC601_EXT / 709 / 2020, 0: RGB format (no YUV hints) */
EGLImageKHR import(EGLDisplay dpy, uint32_t fourcc, uint32_t w, uint32_t h, uint32_t n,
                   const Plane *pl, uint64_t mod, EGLint matrix, bool full_range) noexcept;

/* texture of target (GL_TEXTURE_EXTERNAL_OES / GL_TEXTURE_2D) bound to img, 0 on failure */
GLuint image_texture(GLenum target, EGLImageKHR img) noexcept;

/* A CPU-mapped linear dmabuf: dma-heap "system" (cached), else a linear GBM bo. */
struct Scratch {
    int fd = -1;
    uint8_t *map = nullptr;
    size_t size = 0;
    gbm_bo *bo = nullptr;
    const char *kind = "";
};
bool scratch_alloc(Scratch &s, size_t size, std::string &why) noexcept;
void scratch_free(Scratch &s) noexcept;

/* DMA_BUF_IOCTL_SYNC around CPU reads */
void cpu_read_sync(int fd, bool start) noexcept;

bool has_ext(const char *list, const char *ext) noexcept;

} // namespace gles
