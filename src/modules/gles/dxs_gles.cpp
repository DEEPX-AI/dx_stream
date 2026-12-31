#include <gmodule.h>
#include <gst/gst.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <new>
#include <string>
#include <vector>
#include "dxs_infer_ops.h"
#include "dxs_module.h"
#include "dxs_pre_builtin.h"
#include "dxs_transform.h"
#include "gles_egl.h"

GST_DEBUG_CATEGORY_STATIC(dxs_gles_debug);
#define GST_CAT_DEFAULT dxs_gles_debug

/* NV12 / I420 dmabuf frames -> packed RGB / BGR model input on the GPU (OpenGL ES 3 on a
 * GBM render node). The frame is sampled through an external texture (the driver handles
 * tiling, SAND and YUV -> RGB); a pack shader writes 4 bytes of RGB per fragment into the
 * model input imported as an ABGR8888 (W*3/4)xH render target. */

namespace {

constexpr size_t SRC_CACHE = 32, DST_CACHE = 16;
constexpr uint64_t MAX_AGE = 64; /* frames (source changes) an unused import is kept */

const char *VS = "#version 300 es\n"
                 "void main() {\n"
                 "  vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);\n"
                 "  gl_Position = vec4(p, 0.0, 1.0);\n"
                 "}\n";

/* row 0 of the target (gl_FragCoord.y 0) is the first memory row, like the source */
const char *FS = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
precision highp int;
uniform samplerExternalOES s0;
uniform vec4 u_rect; /* content rect in model pixels */
uniform vec4 u_crop; /* source rect, normalized */
uniform float u_pad;
uniform int u_bgr;
out vec4 o;
vec3 px(float x, float y) {
  vec2 d = (vec2(x, y) - u_rect.xy) / u_rect.zw;
  if (any(lessThan(d, vec2(0.0))) || any(greaterThanEqual(d, vec2(1.0))))
    return vec3(u_pad);
  return texture(s0, u_crop.xy + d * u_crop.zw).rgb;
}
void main() {
  int b0 = int(gl_FragCoord.x) * 4;
  int p0 = b0 / 3;
  int k0 = b0 - p0 * 3;
  vec3 c0 = px(float(p0) + 0.5, gl_FragCoord.y);
  vec3 c1 = px(float(p0 + 1) + 0.5, gl_FragCoord.y);
  if (u_bgr != 0) {
    c0 = c0.bgr;
    c1 = c1.bgr;
  }
  float v[6] = float[6](c0.r, c0.g, c0.b, c1.r, c1.g, c1.b);
  o = vec4(v[k0], v[k0 + 1], v[k0 + 2], v[k0 + 3]);
}
)";

struct PlaneId {
    dev_t dev;
    ino_t ino;
    uint64_t offset;
    uint32_t pitch;
};

struct SrcKey {
    uint32_t fourcc, w, h, n;
    uint64_t mod;
    EGLint matrix;
    bool full;
    PlaneId p[DXS_MAX_PLANES];

    bool operator==(const SrcKey &o) const noexcept
    {
        if (fourcc != o.fourcc || w != o.w || h != o.h || n != o.n || mod != o.mod ||
            matrix != o.matrix || full != o.full)
            return false;
        for (uint32_t i = 0; i < n; i++)
            if (p[i].dev != o.p[i].dev || p[i].ino != o.p[i].ino ||
                p[i].offset != o.p[i].offset || p[i].pitch != o.p[i].pitch)
                return false;
        return true;
    }
};

struct SrcEntry {
    SrcKey key;
    EGLImageKHR img;
    GLuint tex;
    uint64_t used;
};

struct Target {
    PlaneId id;
    EGLImageKHR img;
    GLuint tex, fbo;
    uint64_t used;
};

} // namespace

struct dxs_pre {
    dxs_pre_cfg_t cfg;
    uint32_t kind;
    bool scale_planes;
    EGLDisplay dpy;
    EGLContext ctx;
    GLuint prog, vao;
    GLint u_rect, u_crop, u_pad, u_bgr, u_s0;
    std::vector<SrcEntry> src;
    std::vector<Target> dst;   /* DXS_IN_FD: the model input buffers */
    Target scratch_target;     /* DXS_IN_ADDR */
    gles::Scratch scratch;     /* DXS_IN_ADDR */
    uint64_t tick;
    SrcKey last;
    GLuint tex[2 * DXS_MAX_PLANES]{}, fb[2 * DXS_MAX_PLANES]{};
    std::vector<uint8_t> upload, readback;
};

G_GNUC_PRINTF(3, 4) static int fail(char *msg, int st, const char *fmt, ...) noexcept
{
    if (!msg)
        return st;
    const int n = std::snprintf(msg, DXS_MSG_LEN, "gles: ");
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg + n, DXS_MSG_LEN - n, fmt, ap);
    va_end(ap);
    return st;
}

static uint32_t drm_fourcc(uint32_t pix) noexcept
{
    return pix == DXS_PIX_NV12 ? gles::FOURCC_NV12 : pix == DXS_PIX_I420 ? gles::FOURCC_YUV420 : 0;
}

static uint32_t n_planes(uint32_t pix) noexcept
{
    return pix == DXS_PIX_I420 ? 3 : 2;
}

static EGLint egl_matrix(uint32_t m) noexcept
{
    return m == DXS_MATRIX_BT709    ? EGL_ITU_REC709_EXT
           : m == DXS_MATRIX_BT2020 ? EGL_ITU_REC2020_EXT
                                    : EGL_ITU_REC601_EXT;
}

/* the modifier the frame is imported with */
static uint64_t frame_modifier(const dxs_src_frame_t *f) noexcept
{
    if (!gles::caps().modifiers)
        return gles::MOD_INVALID;
    return f->mem == DXS_MEM_DMABUF ? f->modifier : gles::MOD_LINEAR;
}

static bool has_layout(const dxs_src_frame_t *f) noexcept
{
    return f->fd[0] >= 0 || f->data[0];
}

/* dmabuf size, 0 when unknown */
static uint64_t fd_size(int fd) noexcept
{
    const off_t n = lseek(fd, 0, SEEK_END);
    return n > 0 ? static_cast<uint64_t>(n) : 0;
}

/* Planes inside their dmabufs (drivers do not all check; the GPU would read past the buffer).
 * Linear layouts: the whole plane; tiled / SAND: the plane offset only. */
static bool planes_fit(const dxs_src_frame_t *f) noexcept
{
    const bool linear = f->mem == DXS_MEM_CPU || f->modifier == gles::MOD_LINEAR;
    for (uint32_t i = 0; i < n_planes(f->format); i++) {
        const uint64_t size = fd_size(f->fd[i]);
        if (!size)
            continue;
        uint64_t end = f->offset[i] + 1;
        if (linear) {
            const uint64_t rows = i ? (f->height + 1) / 2 : f->height;
            const uint64_t row = i == 0                      ? f->width
                                 : f->format == DXS_PIX_NV12 ? (f->width + 1) / 2 * 2
                                                             : (f->width + 1) / 2;
            end = f->offset[i] + f->stride[i] * (rows - 1) + row;
        }
        if (end > size)
            return false;
    }
    return true;
}

static int check_cfg(const dxs_pre_cfg_t *cfg, uint32_t kind, char *msg) noexcept
{
    if (kind != DXS_IN_FD && kind != DXS_IN_ADDR && kind != DXS_OUT_FRAME)
        return fail(msg, DXS_ERR_FORMAT, "unsupported destination kind %u", kind);
    if (!cfg->width || !cfg->height || cfg->width * 3 % 4)
        return fail(msg, DXS_ERR_FORMAT, "model input width %u: width * 3 must be a multiple of 4",
                    cfg->width);
    if (cfg->row_stride != cfg->width * 3)
        return fail(msg, DXS_ERR_FORMAT, "model input row stride %u is not packed (%u)",
                    cfg->row_stride, cfg->width * 3);
    if (cfg->size && cfg->size < static_cast<uint64_t>(cfg->height) * cfg->row_stride)
        return fail(msg, DXS_ERR_FORMAT, "model input size too small");
    const dxs_model_info_t *m = static_cast<const dxs_model_info_t *>(cfg->model);
    if (m && (m->num_inputs != 1 || m->inputs[0].dtype != DXS_DTYPE_U8 ||
              m->inputs[0].rank != 4 || m->inputs[0].dims[3] != 3))
        return fail(msg, DXS_ERR_FORMAT, "model input is not NHWC uint8 with 3 channels");
    const int max = gles::caps().max_tex;
    if (cfg->width * 3 / 4 > static_cast<uint32_t>(max) || cfg->height > static_cast<uint32_t>(max))
        return fail(msg, DXS_ERR_FORMAT, "model input %ux%u exceeds the GPU limit %d",
                    cfg->width, cfg->height, max);
    return DXS_OK;
}

/* what can be known without importing */
static int check_frame(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, char *msg) noexcept
{
    const gles::Caps &c = gles::caps();
    const uint32_t fcc = drm_fourcc(f->format);
    if (!fcc)
        return fail(msg, DXS_ERR_FORMAT, "reads NV12 / I420 only, not format %u", f->format);
    if (f->mem == DXS_MEM_DMABUF) {
        if (!c.importable(fcc, f->modifier))
            return fail(msg, DXS_ERR_FORMAT, "%s modifier 0x%016llx is not importable on %s",
                        f->format == DXS_PIX_NV12 ? "NV12" : "I420",
                        static_cast<unsigned long long>(f->modifier), c.renderer.c_str());
    } else if (f->mem == DXS_MEM_CPU) {
        /* only dmabuf-backed CPU frames: the GPU reads them in place, no upload */
        if (!c.importable(fcc, gles::MOD_LINEAR))
            return fail(msg, DXS_ERR_FORMAT, "linear %s is not importable",
                        f->format == DXS_PIX_NV12 ? "NV12" : "I420");
        if (cfg->secondary)
            return fail(msg, DXS_ERR_FORMAT,
                        "system memory object crops are faster on the CPU (libyuv)");
    } else {
        return fail(msg, DXS_ERR_FORMAT, "reads dmabuf frames only, not memory kind %u", f->mem);
    }
    if (!has_layout(f))
        return DXS_OK;
    for (uint32_t i = 0; i < n_planes(f->format); i++)
        if (f->fd[i] < 0)
            return fail(msg, DXS_ERR_FORMAT, "plane %u has no dmabuf fd", i);
    if (!f->width || !f->height || f->width > static_cast<uint32_t>(c.max_tex) ||
        f->height > static_cast<uint32_t>(c.max_tex))
        return fail(msg, DXS_ERR_FORMAT, "frame %ux%u outside the GPU limit %d", f->width,
                    f->height, c.max_tex);
    if (!planes_fit(f))
        return fail(msg, DXS_ERR_FORMAT, "frame planes (offset / stride) exceed their dmabufs");
    return DXS_OK;
}

static bool plane_id(int fd, uint64_t offset, uint32_t pitch, PlaneId &id) noexcept
{
    struct stat st;
    if (fstat(fd, &st) != 0)
        return false;
    id = { st.st_dev, st.st_ino, offset, pitch };
    return true;
}

static bool frame_key(const dxs_src_frame_t *f, SrcKey &k) noexcept
{
    k = {};
    k.fourcc = drm_fourcc(f->format);
    k.w = f->width;
    k.h = f->height;
    k.n = n_planes(f->format);
    k.mod = frame_modifier(f);
    k.matrix = egl_matrix(f->matrix);
    k.full = f->full_range != 0;
    for (uint32_t i = 0; i < k.n; i++) {
        if (i > 0 && f->fd[i] == f->fd[i - 1]) {
            k.p[i] = { k.p[i - 1].dev, k.p[i - 1].ino, f->offset[i], f->stride[i] };
            continue;
        }
        if (!plane_id(f->fd[i], f->offset[i], f->stride[i], k.p[i]))
            return false;
    }
    return true;
}

static EGLImageKHR import_frame(EGLDisplay dpy, const dxs_src_frame_t *f, const SrcKey &k) noexcept
{
    if (!planes_fit(f))
        return EGL_NO_IMAGE_KHR;
    gles::Plane pl[DXS_MAX_PLANES];
    for (uint32_t i = 0; i < k.n; i++)
        pl[i] = { f->fd[i], f->offset[i], f->stride[i] };
    return gles::import(dpy, k.fourcc, k.w, k.h, k.n, pl, k.mod, k.matrix, k.full);
}

/* model input at fd + offset as the (W*3/4)xH ABGR8888 target */
static bool make_target(dxs_pre *p, int fd, uint64_t offset, Target &t) noexcept
{
    const gles::Plane pl = { fd, offset, p->cfg.row_stride };
    const uint64_t mod = gles::caps().modifiers ? gles::MOD_LINEAR : gles::MOD_INVALID;
    t.fbo = t.tex = 0;
    t.img = gles::import(p->dpy, gles::FOURCC_ABGR8888, p->cfg.width * 3 / 4, p->cfg.height, 1,
                         &pl, mod, 0, false);
    if (t.img == EGL_NO_IMAGE_KHR)
        return false;
    if ((t.tex = gles::image_texture(GL_TEXTURE_2D, t.img))) {
        glGenFramebuffers(1, &t.fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            return true;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (t.fbo)
        glDeleteFramebuffers(1, &t.fbo);
    if (t.tex)
        glDeleteTextures(1, &t.tex);
    gles::procs().destroy_image(p->dpy, t.img);
    t = {};
    return false;
}

static void drop_target(dxs_pre *p, Target &t) noexcept
{
    if (t.fbo)
        glDeleteFramebuffers(1, &t.fbo);
    if (t.tex)
        glDeleteTextures(1, &t.tex);
    if (t.img != EGL_NO_IMAGE_KHR && t.img)
        gles::procs().destroy_image(p->dpy, t.img);
    t = {};
}

static void drop_src(dxs_pre *p, SrcEntry &e) noexcept
{
    if (e.tex)
        glDeleteTextures(1, &e.tex);
    if (e.img != EGL_NO_IMAGE_KHR)
        gles::procs().destroy_image(p->dpy, e.img);
}

/* forget imports not used for MAX_AGE frames (pools that were freed) */
static void age_out(dxs_pre *p) noexcept
{
    for (size_t i = p->src.size(); i-- > 0;)
        if (p->tick - p->src[i].used > MAX_AGE) {
            drop_src(p, p->src[i]);
            p->src.erase(p->src.begin() + static_cast<std::ptrdiff_t>(i));
        }
    for (size_t i = p->dst.size(); i-- > 0;)
        if (p->tick - p->dst[i].used > MAX_AGE) {
            drop_target(p, p->dst[i]);
            p->dst.erase(p->dst.begin() + static_cast<std::ptrdiff_t>(i));
        }
}

/* context current */
static GLuint source_texture(dxs_pre *p, const dxs_src_frame_t *f) noexcept
{
    SrcKey k;
    if (!frame_key(f, k))
        return 0;
    if (!(k == p->last)) {
        p->last = k;
        p->tick++;
        age_out(p);
    }
    for (SrcEntry &e : p->src)
        if (e.key == k) {
            e.used = p->tick;
            return e.tex;
        }
    SrcEntry e = { k, import_frame(p->dpy, f, k), 0, p->tick };
    if (e.img == EGL_NO_IMAGE_KHR)
        return 0;
    GST_DEBUG_OBJECT(p->cfg.log, "import frame fd=%d %ux%u modifier=%#" G_GINT64_MODIFIER
                     "x cached=%zu", f->fd[0], f->width, f->height, k.mod, p->src.size());
    if (!(e.tex = gles::image_texture(GL_TEXTURE_EXTERNAL_OES, e.img))) {
        drop_src(p, e);
        return 0;
    }
    if (p->src.size() >= SRC_CACHE) {
        size_t lru = 0;
        for (size_t i = 1; i < p->src.size(); i++)
            if (p->src[i].used < p->src[lru].used)
                lru = i;
        drop_src(p, p->src[lru]);
        p->src.erase(p->src.begin() + static_cast<std::ptrdiff_t>(lru));
    }
    p->src.push_back(e);
    return e.tex;
}

/* context current */
static GLuint target_fbo(dxs_pre *p, const dxs_in_buf_t *dst) noexcept
{
    if (p->kind != DXS_IN_FD)
        return p->scratch_target.fbo;
    PlaneId id;
    if (!plane_id(dst->fd, dst->offset, p->cfg.row_stride, id))
        return 0;
    for (Target &t : p->dst)
        if (t.id.dev == id.dev && t.id.ino == id.ino && t.id.offset == id.offset) {
            t.used = p->tick;
            return t.fbo;
        }
    const uint64_t size = fd_size(dst->fd);
    if (size && dst->offset + static_cast<uint64_t>(p->cfg.height) * p->cfg.row_stride > size)
        return 0;
    Target t = {};
    if (!make_target(p, dst->fd, dst->offset, t))
        return 0;
    GST_DEBUG_OBJECT(p->cfg.log, "import target fd=%d offset=%" G_GUINT64_FORMAT " cached=%zu",
                     dst->fd, dst->offset, p->dst.size());
    t.id = id;
    t.used = p->tick;
    if (p->dst.size() >= DST_CACHE) {
        size_t lru = 0;
        for (size_t i = 1; i < p->dst.size(); i++)
            if (p->dst[i].used < p->dst[lru].used)
                lru = i;
        drop_target(p, p->dst[lru]);
        p->dst.erase(p->dst.begin() + static_cast<std::ptrdiff_t>(lru));
    }
    p->dst.push_back(t);
    return t.fbo;
}

static GLuint compile(GLenum type, const char *src, std::string &why) noexcept
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        why = std::string("shader: ") + log;
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static bool make_program(dxs_pre *p, std::string &why) noexcept
{
    GLuint v = compile(GL_VERTEX_SHADER, VS, why);
    GLuint f = v ? compile(GL_FRAGMENT_SHADER, FS, why) : 0;
    if (f) {
        p->prog = glCreateProgram();
        glAttachShader(p->prog, v);
        glAttachShader(p->prog, f);
        glLinkProgram(p->prog);
        GLint ok = 0;
        glGetProgramiv(p->prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            why = "program link failed";
            glDeleteProgram(p->prog);
            p->prog = 0;
        }
    }
    if (v)
        glDeleteShader(v);
    if (f)
        glDeleteShader(f);
    if (!p->prog)
        return false;
    p->u_rect = glGetUniformLocation(p->prog, "u_rect");
    p->u_crop = glGetUniformLocation(p->prog, "u_crop");
    p->u_pad = glGetUniformLocation(p->prog, "u_pad");
    p->u_bgr = glGetUniformLocation(p->prog, "u_bgr");
    p->u_s0 = glGetUniformLocation(p->prog, "s0");
    glGenVertexArrays(1, &p->vao);
    return true;
}

static void free_pre(dxs_pre *p) noexcept
{
    if (p->ctx != EGL_NO_CONTEXT) {
        gles::Current cur(p->dpy, p->ctx);
        if (cur.ok()) {
            glDeleteFramebuffers(2 * DXS_MAX_PLANES, p->fb);
            glDeleteTextures(2 * DXS_MAX_PLANES, p->tex);
            for (SrcEntry &e : p->src)
                drop_src(p, e);
            for (Target &t : p->dst)
                drop_target(p, t);
            drop_target(p, p->scratch_target);
            if (p->vao)
                glDeleteVertexArrays(1, &p->vao);
            if (p->prog)
                glDeleteProgram(p->prog);
        } else {
            /* the images at least; GL objects go with the context */
            for (SrcEntry &e : p->src)
                gles::procs().destroy_image(p->dpy, e.img);
            for (Target &t : p->dst)
                gles::procs().destroy_image(p->dpy, t.img);
            if (p->scratch_target.img)
                gles::procs().destroy_image(p->dpy, p->scratch_target.img);
        }
        p->src.clear();
        p->dst.clear();
    }
    if (p->ctx != EGL_NO_CONTEXT)
        eglDestroyContext(p->dpy, p->ctx);
    /* a GBM scratch bo goes before its device (the last unref destroys it) */
    gles::scratch_free(p->scratch);
    if (p->dpy != EGL_NO_DISPLAY)
        gles::display_unref();
    delete p;
}

/* Secondary is allowed: an object crop costs 0.15 ms (N97) / 0.8 ms (Pi5) against 0.07 ms in
 * libyuv, but tiled / SAND decoder dmabufs have no CPU path. System memory frames are left to
 * libyuv for object crops (check_frame). */
static int gles_available(uint32_t secondary, char msg[DXS_MSG_LEN]) noexcept
{
    (void)secondary;
    const gles::Caps &c = gles::caps();
    if (!c.ok)
        return fail(msg, c.absent ? DXS_ERR_NOT_FOUND : DXS_ERR_DEVICE, "%s", c.why.c_str());
    return DXS_OK;
}

/* the frame imports (layout known): one EGLImage made and dropped */
static int try_import(const dxs_src_frame_t *f, char *msg) noexcept
{
    std::string why;
    EGLDisplay dpy = gles::display_ref(why);
    if (dpy == EGL_NO_DISPLAY)
        return fail(msg, DXS_ERR_DEVICE, "%s", why.c_str());
    SrcKey k;
    int st = DXS_OK;
    if (!frame_key(f, k)) {
        st = fail(msg, DXS_ERR_FORMAT, "frame fds are not valid");
    } else {
        EGLImageKHR img = import_frame(dpy, f, k);
        if (img == EGL_NO_IMAGE_KHR)
            st = fail(msg, DXS_ERR_FORMAT, "%ux%u frame (modifier 0x%llx, stride %u) does not "
                      "import: EGL error 0x%x", f->width, f->height,
                      static_cast<unsigned long long>(k.mod), f->stride[0], eglGetError());
        else
            gles::procs().destroy_image(dpy, img);
    }
    gles::display_unref();
    return st;
}

/* the model input's pitch imports as a render target (B-8: Mali-G610 refuses 224x224 RGB,
 * pitch 672); asked once per size so caps negotiation can leave such models to the CPU */
static int try_target(const dxs_pre_cfg_t *cfg, char *msg) noexcept
{
    static std::mutex lock;
    static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, bool> seen;
    const auto key = std::make_tuple(cfg->width, cfg->height, cfg->row_stride);
    std::lock_guard<std::mutex> lk(lock);
    auto e = seen.find(key);
    bool ok = e != seen.end() && e->second;
    if (e == seen.end()) {
        std::string why;
        EGLDisplay dpy = gles::display_ref(why);
        if (dpy == EGL_NO_DISPLAY)
            return fail(msg, DXS_ERR_DEVICE, "%s", why.c_str());
        gles::Scratch buf;
        if (!gles::scratch_alloc(buf, static_cast<size_t>(cfg->height) * cfg->row_stride, why)) {
            gles::display_unref();
            return fail(msg, DXS_ERR_NO_MEMORY, "%s", why.c_str());
        }
        const gles::Plane pl = { buf.fd, 0, cfg->row_stride };
        const uint64_t mod = gles::caps().modifiers ? gles::MOD_LINEAR : gles::MOD_INVALID;
        EGLImageKHR img = gles::import(dpy, gles::FOURCC_ABGR8888, cfg->width * 3 / 4,
                                       cfg->height, 1, &pl, mod, 0, false);
        ok = img != EGL_NO_IMAGE_KHR;
        if (ok)
            gles::procs().destroy_image(dpy, img);
        gles::scratch_free(buf);
        gles::display_unref();
        seen[key] = ok;
    }
    return ok ? DXS_OK
              : fail(msg, DXS_ERR_FORMAT, "a %ux%u RGB target (pitch %u) is not renderable",
                     cfg->width, cfg->height, cfg->row_stride);
}

// Scale each plane independently. Sampling NV12 through an external RGB texture
// here would apply two unwanted color conversions and change the chroma samples.
static int scale_check(const dxs_src_frame_t *f, const dxs_pre_cfg_t *c, char *msg)
{
    const auto limit = static_cast<uint32_t>(gles::caps().max_tex);
    if ((f->mem != DXS_MEM_CPU && !(f->mem == DXS_MEM_DMABUF && drm_fourcc(f->format))) ||
        f->format > DXS_PIX_BGR || dxs_pre_color(f->format) != c->color ||
        !c->width || !c->height || c->width > limit || c->height > limit ||
        f->width > limit || f->height > limit)
        return fail(msg, DXS_ERR_FORMAT, "plane scaling requires same-format frames within GPU limits");
    if (f->mem == DXS_MEM_DMABUF && f->modifier &&
        !gles::caps().importable(drm_fourcc(f->format), f->modifier))
        return fail(msg, DXS_ERR_FORMAT, "unsupported scale modifier");
    /* planes are imported one by one as linear R8 / GR8: Broadcom SAND has no such view */
    if (f->mem == DXS_MEM_DMABUF && (f->modifier >> 56) == 0x07)
        return fail(msg, DXS_ERR_FORMAT, "SAND frames are scaled after a CPU detile");
    if (f->mem == DXS_MEM_DMABUF && has_layout(f) && !planes_fit(f))
        return fail(msg, DXS_ERR_FORMAT, "unsupported plane layout");
    return DXS_OK;
}

// Import luma and chroma separately, retaining the decoder's modifier and offsets.
static bool bind_plane(dxs_pre *p, const dxs_src_frame_t *f, uint32_t i, int w, int h, int n)
{
    const gles::Plane plane{f->fd[i], f->offset[i], f->stride[i]};
    const uint32_t fmt = n == 1 ? gles::fourcc('R','8',' ',' ') : gles::fourcc('G','R','8','8');
    auto image = gles::import(p->dpy, fmt, w, h, 1, &plane, frame_modifier(f), 0, false);
    if (image == EGL_NO_IMAGE_KHR)
        return false;
    glBindTexture(GL_TEXTURE_2D, p->tex[2 * i]);
    gles::procs().image_target_texture(GL_TEXTURE_2D, image);
    gles::procs().destroy_image(p->dpy, image);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, p->fb[2 * i]);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, p->tex[2 * i], 0);
    return glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
           glGetError() == GL_NO_ERROR;
}

static int scale_planes(dxs_pre *p, const dxs_src_frame_t *f, const dxs_in_buf_t *dst,
                        dxs_placement_t *pl, char *msg) noexcept
{
    if (!dst || !f->n_planes || f->n_planes > DXS_MAX_PLANES)
        return fail(msg, DXS_ERR_INVALID, "missing destination or invalid plane count");
    auto *d = static_cast<dxs_dst_frame_t *>(dst->slot);
    gles::Current cur(p->dpy, p->ctx);
    if (!cur.ok() || !d)
        return fail(msg, DXS_ERR_DEVICE, "cannot bind scale context or output");
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (uint32_t i = 0; i < f->n_planes; ++i) {
        const int n = f->format >= DXS_PIX_RGB ? 3 : (i && f->format == DXS_PIX_NV12 ? 2 : 1);
        const GLenum fmt = n == 3 ? GL_RGB : n == 2 ? GL_RG : GL_RED;
        const GLenum internal = n == 3 ? GL_RGB8 : n == 2 ? GL_RG8 : GL_R8;
        const int w = i ? (f->width + 1) / 2 : f->width;
        const int h = i ? (f->height + 1) / 2 : f->height;
        const int ow = i ? (p->cfg.width + 1) / 2 : p->cfg.width;
        const int oh = i ? (p->cfg.height + 1) / 2 : p->cfg.height;
        const bool dma = f->mem == DXS_MEM_DMABUF;
        if ((!dma && !f->data[i]) || !d->data[i] || f->stride[i] < uint32_t(w * n) || d->stride[i] < uint32_t(ow * n))
            return fail(msg, DXS_ERR_FORMAT, "bad plane %u", i);
        const auto *src = f->data[i];
        if (!dma && f->stride[i] % n) {
            if (p->upload.size() < size_t(w) * h * n)
                return fail(msg, DXS_ERR_FORMAT, "plane %u layout changed", i);
            for (int y = 0; y < h; y++)
                std::memcpy(p->upload.data() + size_t(y) * w * n, src + size_t(y) * f->stride[i], w * n);
            src = p->upload.data();
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, f->stride[i] % n ? w : f->stride[i] / n);
        GLuint *tex = p->tex + 2 * i, *fb = p->fb + 2 * i;
        if (!tex[0]) {
            glGenTextures(2, tex);
            glGenFramebuffers(2, fb);
            for (int j = dma ? 1 : 0; j < 2; j++) {
                glBindTexture(GL_TEXTURE_2D, tex[j]);
                glTexStorage2D(GL_TEXTURE_2D, 1, internal, j ? ow : w, j ? oh : h);
                glBindFramebuffer(GL_FRAMEBUFFER, fb[j]);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[j], 0);
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                    return fail(msg, DXS_ERR_FORMAT, "plane %u framebuffer incomplete", i);
            }
        }
        if (dma) {
            if (!bind_plane(p, f, i, w, h, n))
                return fail(msg, DXS_ERR_FORMAT, "cannot import plane %u for scaling", i);
        } else {
            glBindTexture(GL_TEXTURE_2D, tex[0]);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, fmt, GL_UNSIGNED_BYTE, src);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fb[0]);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb[1]);
        glBlitFramebuffer(0, 0, w, h, 0, 0, ow, oh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fb[1]);
        GLint read = 0, type = 0;
        glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT, &read);
        glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &type);
        if (GLenum(read) == fmt && type == GL_UNSIGNED_BYTE && d->stride[i] % n == 0) {
            glPixelStorei(GL_PACK_ROW_LENGTH, d->stride[i] / n);
            glReadPixels(0, 0, ow, oh, fmt, GL_UNSIGNED_BYTE, d->data[i]);
        } else {
            glPixelStorei(GL_PACK_ROW_LENGTH, 0);
            glReadPixels(0, 0, ow, oh, GL_RGBA, GL_UNSIGNED_BYTE, p->readback.data());
            for (int y = 0; y < oh; y++)
                for (int x = 0; x < ow; x++)
                    std::memcpy(d->data[i] + size_t(y) * d->stride[i] + x * n,
                                p->readback.data() + (size_t(y) * ow + x) * 4, n);
        }
        GLenum error = glGetError();
        if (error)
            return fail(msg, DXS_ERR_FAILED, "scale plane %u GL error 0x%x", i, error);
    }
    if (pl)
        *pl = {{0, 0, int(f->width), int(f->height)}, {0, 0, int(p->cfg.width), int(p->cfg.height)}};
    return DXS_OK;
}

/* The external-texture shader handles YUV -> packed RGB/BGR. Same-format
 * video never crosses color spaces: blit the original planes instead. */
static int check_path(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                      bool &scale, char *msg) noexcept
{
    const auto &caps = gles::caps();
    if (!caps.ok)
        return fail(msg, DXS_ERR_DEVICE, "%s", caps.why.c_str());
    if (kind == DXS_OUT_FRAME) {
        if (!dxs_pre_video_cfg(cfg))
            return fail(msg, DXS_ERR_FORMAT, "invalid video configuration");
        if (cfg->color == dxs_pre_color(f->format)) {
            scale = true;
            return scale_check(f, cfg, msg);
        }
        if (!dxs_pre_packed(cfg->color))
            return fail(msg, DXS_ERR_FORMAT, "color conversion requires RGB or BGR output");
    }
    int st = check_cfg(cfg, kind, msg);
    return st ? st : check_frame(f, cfg, msg);
}

static int gles_probe(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                      char msg[DXS_MSG_LEN]) noexcept
{
    bool scale = false;
    int st = check_path(f, cfg, kind, scale, msg);
    if (!st && !scale)
        st = try_target(cfg, msg);
    if (!st && !scale && f->fd[0] >= 0)
        st = try_import(f, msg);
    GST_DEBUG_OBJECT(cfg->log, "probe kind=%u %ux%u format=%u mem=%u: %s", kind, f->width,
                     f->height, f->format, f->mem, st ? msg : "taken");
    return st;
}

static int gles_create(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                       dxs_pre_t **out, dxs_path_spec_t *spec, char msg[DXS_MSG_LEN]) noexcept
{
    (void)spec;
    *out = nullptr;
    bool scale = false;
    int st = check_path(f, cfg, kind, scale, msg);
    if (st)
        return st;
    dxs_pre *p = new (std::nothrow) dxs_pre();
    if (!p)
        return fail(msg, DXS_ERR_NO_MEMORY, "out of memory");
    p->cfg = *cfg;
    p->cfg.model = nullptr;
    p->cfg.library = p->cfg.config = nullptr;
    p->kind = kind;
    p->scale_planes = scale;
    p->dpy = EGL_NO_DISPLAY;
    p->ctx = EGL_NO_CONTEXT;
    p->scratch_target.img = EGL_NO_IMAGE_KHR;
    std::string why;
    if ((p->dpy = gles::display_ref(why)) == EGL_NO_DISPLAY) {
        free_pre(p);
        return fail(msg, DXS_ERR_DEVICE, "%s", why.c_str());
    }
    if ((p->ctx = gles::context_create(p->dpy, why)) == EGL_NO_CONTEXT) {
        free_pre(p);
        return fail(msg, DXS_ERR_DEVICE, "%s", why.c_str());
    }
    if (scale) {
        try {
            if (f->mem == DXS_MEM_CPU) {
                if (f->format >= DXS_PIX_RGB && f->stride[0] % 3)
                    p->upload.resize(size_t(f->width) * f->height * 3);
                if (f->format == DXS_PIX_NV12 && f->stride[1] % 2)
                    p->upload.resize(size_t((f->width + 1) / 2) * ((f->height + 1) / 2) * 2);
            }
            p->readback.resize(size_t(cfg->width) * cfg->height * 4);
        } catch (...) {
            free_pre(p);
            return fail(msg, DXS_ERR_NO_MEMORY, "scale staging allocation failed");
        }
        *out = p;
        return DXS_OK;
    }
    {
        gles::Current cur(p->dpy, p->ctx);
        if (!cur.ok())
            st = fail(msg, DXS_ERR_DEVICE, "eglMakeCurrent failed 0x%x", eglGetError());
        else if (!make_program(p, why))
            st = fail(msg, DXS_ERR_FAILED, "%s", why.c_str());
        const size_t bytes = static_cast<size_t>(cfg->height) * cfg->row_stride;
        gles::Scratch probe_buf;
        gles::Scratch &buf = kind != DXS_IN_FD ? p->scratch : probe_buf;
        /* DXS_IN_FD: a buffer of the model input's pitch must be renderable */
        if (!st && !gles::scratch_alloc(buf, bytes, why))
            st = fail(msg, DXS_ERR_NO_MEMORY, "%s", why.c_str());
        if (!st && !make_target(p, buf.fd, 0, p->scratch_target))
            st = fail(msg, DXS_ERR_FORMAT, "a %ux%u RGB target (pitch %u) is not renderable",
                      cfg->width, cfg->height, cfg->row_stride);
        if (kind == DXS_IN_FD) {
            drop_target(p, p->scratch_target);
            gles::scratch_free(probe_buf);
        }
        if (!st && f->fd[0] >= 0 && !source_texture(p, f))
            st = fail(msg, DXS_ERR_FORMAT, "%ux%u frame (modifier 0x%llx, stride %u) does not "
                      "import: EGL error 0x%x", f->width, f->height,
                      static_cast<unsigned long long>(frame_modifier(f)), f->stride[0],
                      eglGetError());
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

static int gles_run(dxs_pre_t *pre, const dxs_src_frame_t *f, const dxs_recti_t *crop,
                    const dxs_pre_target_t *target, const dxs_in_buf_t *dst, dxs_placement_t *pl,
                    char msg[DXS_MSG_LEN]) noexcept
{
    (void)target;
    dxs_pre *p = pre;
    if (p->kind == DXS_OUT_FRAME &&
        (crop || !dxs_pre_frame_ok(dst, p->cfg.color, p->cfg.width, p->cfg.height, p->cfg.row_stride)))
        return fail(msg, DXS_ERR_INVALID, "invalid video destination or crop");
    if (p->scale_planes)
        return scale_planes(p, f, dst, pl, msg);
    const dxs_pre_cfg_t *c = &p->cfg;
    const uint64_t bytes = static_cast<uint64_t>(c->height) * c->row_stride;
    if (!dst || (p->kind == DXS_IN_FD ? dst->fd < 0 : !dst->data) ||
        (dst->size && dst->size < bytes))
        return fail(msg, DXS_ERR_INVALID, "input buffer missing or smaller than the model input");
    if (!drm_fourcc(f->format) || (f->mem != DXS_MEM_DMABUF && f->mem != DXS_MEM_CPU))
        return fail(msg, DXS_ERR_FORMAT, "frame format %u / memory %u not readable", f->format,
                    f->mem);
    for (uint32_t i = 0; i < n_planes(f->format); i++)
        if (f->fd[i] < 0)
            return fail(msg, DXS_ERR_FORMAT, "frame plane %u is not a dmabuf", i);
    const dxs_recti_t r = dxs_pre_crop(f, crop, c, 1);
    if (r.w <= 0 || r.h <= 0)
        return fail(msg, DXS_ERR_FORMAT, "empty crop");
    const dxs_recti_t lb = dxs_letterbox_rect(static_cast<int>(c->width),
                                              static_cast<int>(c->height), r.w, r.h,
                                              c->keep_ratio != 0);

    GST_TRACE_OBJECT(c->log, "run %ux%u crop %d,%d %dx%d", f->width, f->height, r.x, r.y, r.w,
                     r.h);
    gles::Current cur(p->dpy, p->ctx);
    if (!cur.ok())
        return fail(msg, DXS_ERR_FAILED, "eglMakeCurrent failed 0x%x", eglGetError());
    GLuint tex = source_texture(p, f);
    if (!tex)
        return fail(msg, DXS_ERR_FORMAT, "%ux%u frame (modifier 0x%llx) does not import: EGL "
                    "error 0x%x", f->width, f->height,
                    static_cast<unsigned long long>(frame_modifier(f)), eglGetError());
    GLuint fbo = target_fbo(p, dst);
    if (!fbo)
        return fail(msg, DXS_ERR_FAILED,
                    "input buffer fd %d offset %llu is too small or not renderable", dst->fd,
                    static_cast<unsigned long long>(dst->offset));
    while (glGetError() != GL_NO_ERROR) {
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, static_cast<GLsizei>(c->width * 3 / 4), static_cast<GLsizei>(c->height));
    glUseProgram(p->prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    glUniform1i(p->u_s0, 0);
    glUniform4f(p->u_rect, static_cast<float>(lb.x), static_cast<float>(lb.y),
                static_cast<float>(lb.w), static_cast<float>(lb.h));
    const float fw = static_cast<float>(f->width), fh = static_cast<float>(f->height);
    glUniform4f(p->u_crop, static_cast<float>(r.x) / fw, static_cast<float>(r.y) / fh,
                static_cast<float>(r.w) / fw, static_cast<float>(r.h) / fh);
    glUniform1f(p->u_pad, static_cast<float>(c->pad_value & 0xff) / 255.0f);
    glUniform1i(p->u_bgr, c->color == DXS_COLOR_BGR);
    glBindVertexArray(p->vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glFinish();
    const GLenum err = glGetError();
    if (err != GL_NO_ERROR)
        return fail(msg, DXS_ERR_FAILED, "GL error 0x%x", err);
    if (p->kind != DXS_IN_FD) {
        gles::cpu_read_sync(p->scratch.fd, true);
        std::memcpy(dst->data, p->scratch.map, bytes);
        gles::cpu_read_sync(p->scratch.fd, false);
    }
    if (pl)
        *pl = { r, lb };
    return DXS_OK;
}

static void gles_destroy(dxs_pre_t *pre) noexcept
{
    if (!pre)
        return;
    GST_DEBUG_OBJECT(pre->cfg.log, "destroy sources=%zu targets=%zu", pre->src.size(),
                     pre->dst.size());
    free_pre(pre);
}

static const dxs_preprocess_ops_t gles_pre_ops = {
    "gles",
    DXS_MEM_BIT(DXS_MEM_DMABUF) | DXS_MEM_BIT(DXS_MEM_CPU),
    DXS_IN_BIT(DXS_IN_FD) | DXS_IN_BIT(DXS_IN_ADDR) | DXS_IN_BIT(DXS_OUT_FRAME),
    gles_available,
    gles_probe,
    gles_create,
    gles_run,
    gles_destroy,
};

static const dxs_module_info_t info = { DXS_MODULE_ABI, "gles", DXS_OPS_NONE, nullptr, &gles_pre_ops, nullptr };

extern "C" G_MODULE_EXPORT const dxs_module_info_t *dxs_module_entry(void) noexcept
{
    static const bool init = [] {
        GST_DEBUG_CATEGORY_INIT(dxs_gles_debug, "dxs-gles", 0, "DX-Stream GLES preprocess module");
        return true;
    }();
    (void)init;
    return &info;
}
