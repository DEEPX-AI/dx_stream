#include "video_backend.h"
#include "dxinfer/mem_adapter.h"
#include "dxs_module.h"
#include "dxs_pre_builtin.h"
#include <gst/allocators/gstdmabuf.h>
#include <atomic>
#include <cstring>
#include <new>
#ifdef __linux__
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
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#define DXS_DMA_HEAP
#endif

namespace
{
struct Backend {
    std::atomic<const char *> name{"auto"};
    GstBuffer *upload = nullptr;
    mem_caps_t src{}, dst{};
    mem_key_t key{};
    uint32_t pitch = 0;
    const dxs_preprocess_ops_t *ops = nullptr;
    dxs_pre_t *ctx = nullptr;
    uint32_t kind = 0;
    bool map_input = false; // Retry linear DMABuf as CPU planes until the next caps event.
    std::atomic<bool> refused{false};
    guint stale = 0; // frames dropped on the refused caps
    guint relays = 1;
    std::atomic<gint> device{-1};
    void clear()
    {
        if (ctx)
            ops->destroy(ctx);
        ctx = nullptr;
        ops = nullptr;
    }
    void reset()
    {
        clear();
        gst_clear_buffer(&upload);
        map_input = false;
        stale = 0;
        device = -1;
    }
    ~Backend()
    {
        reset();
    }
};
constexpr guint kStaleFrames = 64;

Backend &state(GstBaseTransform *bt)
{
    return *static_cast<Backend *>(g_object_get_data(G_OBJECT(bt), "dxs-video"));
}

const dxs_preprocess_ops_t *lookup(const char *name)
{
    if (!strcmp(name, "libyuv"))
        return &dxs_pre_libyuv;
    const auto *mi = dxs_module_load(nullptr, name, nullptr);
    return mi ? static_cast<const dxs_preprocess_ops_t *>(mi->pre) : nullptr;
}

bool enabled(const Backend &b, const char *name, uint32_t kind = DXS_OUT_FRAME)
{
    const auto *selected = b.name.load();
    if (b.refused || (strcmp(selected, "auto") && strcmp(selected, name)))
        return false;
    char msg[DXS_MSG_LEN]{};
    const auto *ops = lookup(name);
    return ops && (ops->dst_kinds & DXS_IN_BIT(kind)) &&
           (!ops->available || ops->available(0, msg) == DXS_OK);
}

// Pi decoders may deliver SAND128 as system memory or as two DMABufs.
// The shared adapter can detile CPU-readable planes before backend selection.
bool sand_enabled(const Backend &b)
{
    return enabled(b, "libyuv") || enabled(b, "gles");
}

bool heap_available()
{
#ifdef DXS_DMA_HEAP
    return access("/dev/dma_heap/system", R_OK | W_OK) == 0;
#else
    return false;
#endif
}

GstBaseTransformClass *parent(GstBaseTransform *bt)
{
    return GST_BASE_TRANSFORM_CLASS(g_type_class_peek_parent(G_OBJECT_GET_CLASS(bt)));
}

/* Check fixed device caps for ACCEPT_CAPS, filtered CAPS and set_caps alike.
 * The actual strides and fd layout are only known when the buffer arrives. */
bool memory_supported(GstBaseTransform *bt, GstPadDirection dir, const GstCaps *caps)
{
    const auto &b = state(bt);
    if (!gst_caps_is_fixed(caps))
        return true;
    if (dxs_vnpu_caps_has_feature(caps, 0))
        return enabled(b, "vnpu", dir == GST_PAD_SRC ? DXS_OUT_DEVICE : DXS_OUT_FRAME);
    if (!mem_caps_is_dmabuf(caps))
        return true;
    if (dir == GST_PAD_SRC)
        return heap_available();

    const auto *s = gst_caps_get_structure(caps, 0);
    const auto *format = gst_structure_get_string(s, "format");
    if (format && !strcmp(format, "NV12_128C8"))
        return sand_enabled(b);
    const bool gles = enabled(b, "gles");
    if (!gles && !enabled(b, "rga"))
        return false;
    if (!format || strcmp(format, "DMA_DRM"))
        return true;
    const char *drm = gst_structure_get_string(s, "drm-format");
    uint32_t pix;
    uint64_t mod;
    if (!drm || !mem_pix_from_drm(drm, &pix, &mod))
        return false;
    // gles converts 8-bit SAND in place and scales it after the CPU detile.
    if (!mod || (mem_is_sand(mod) && pix == DXS_PIX_NV12 && (gles || !strcmp(b.name, "auto"))))
        return true;
    if (!gles)
        return false;
    // Only EGL can import non-linear images. Reject unknown modifiers before allocation.
    dxs_src_frame_t f{};
    f.mem = DXS_MEM_DMABUF;
    f.format = pix;
    f.modifier = mod;
    for (int &fd : f.fd)
        fd = -1;
    gint w = 0, h = 0;
    gst_structure_get_int(s, "width", &w);
    gst_structure_get_int(s, "height", &h);
    dxs_pre_cfg_t cfg{};
    cfg.width = f.width = w > 0 ? w : 1;
    cfg.height = f.height = h > 0 ? h : 1;
    cfg.color = dxs_pre_color(pix);
    cfg.log = GST_OBJECT(bt);
    char msg[DXS_MSG_LEN]{};
    return lookup("gles")->probe(&f, &cfg, DXS_OUT_FRAME, msg) == DXS_OK;
}

gboolean accept_caps(GstBaseTransform *bt, GstPadDirection dir, GstCaps *caps)
{
    return parent(bt)->accept_caps(bt, dir, caps) && memory_supported(bt, dir, caps);
}

gboolean configure(GstBaseTransform *bt, GstCaps *in, GstCaps *out)
{
    Backend &b = state(bt);
    b.reset();
    char msg[DXS_MSG_LEN]{};
    if (!mem_caps_parse(in, &b.src, msg) || !mem_caps_parse(out, &b.dst, msg)) {
        GST_ELEMENT_ERROR(bt, CORE, NEGOTIATION, ("Cannot use the caps"), ("caps refused: %s", msg));
        return FALSE;
    }
    if (!memory_supported(bt, GST_PAD_SINK, in) || !memory_supported(bt, GST_PAD_SRC, out))
        return FALSE;
    if (!strcmp(b.name, "invalid")) {
        GST_ELEMENT_ERROR(bt, CORE, NEGOTIATION, ("Invalid backend selection"), (nullptr));
        return FALSE;
    }
    if (b.dst.mem == DXS_MEM_VNPU) {
        if (b.src.mem != DXS_MEM_VNPU)
            return FALSE;
        GstQuery *q = dxs_vnpu_consumers_query_new();
        gst_pad_peer_query(bt->srcpad, q);
        b.relays = MAX(1u, dxs_vnpu_consumers_query_count(q));
        b.device = dxs_vnpu_consumers_query_device(q);
        gst_query_unref(q);
        if (b.device == DXS_VNPU_DEVICE_CONFLICT)
            return FALSE;
    }
    // GstVideoFilter needs plain pixel formats, including for DMA_DRM caps.
    GstCaps *plain = gst_video_info_to_caps(&b.src.info);
    gboolean ok = parent(bt)->set_caps(bt, plain, out);
    gst_caps_unref(plain);
    gst_base_transform_set_in_place(bt, FALSE);
    gst_base_transform_set_passthrough(bt, ok && gst_caps_is_equal(in, out));
    return ok;
}

gboolean query(GstBaseTransform *bt, GstPadDirection dir, GstQuery *q)
{
    if (dir == GST_PAD_SINK && dxs_vnpu_consumers_query_is(q)) {
        if (gst_base_transform_is_passthrough(bt))
            return gst_pad_peer_query(bt->srcpad, q);
        dxs_vnpu_consumers_query_add(q, state(bt).device);
        return TRUE;
    }
    if (GST_QUERY_TYPE(q) == GST_QUERY_CAPS) {
        GstCaps *filter = nullptr;
        gst_query_parse_caps(q, &filter);
        if (filter && !memory_supported(bt, dir, filter)) {
            GstCaps *empty = gst_caps_new_empty();
            gst_query_set_caps_result(q, empty);
            gst_caps_unref(empty);
            return TRUE;
        }
    }
    return parent(bt)->query(bt, dir, q);
}

gboolean allocation(GstBaseTransform *bt, GstQuery *decide, GstQuery *q)
{
    if (!parent(bt)->propose_allocation(bt, decide, q))
        return FALSE;
    if (!gst_query_find_allocation_meta(q, GST_VIDEO_META_API_TYPE, nullptr))
        gst_query_add_allocation_meta(q, GST_VIDEO_META_API_TYPE, nullptr);
    return TRUE;
}

GstBuffer *linear_buffer(gsize bytes)
{
#ifdef DXS_DMA_HEAP
    // Only advertise linear DMABuf output. Never attach DMABuf caps to malloc memory.
    dma_heap_allocation_data a{};
    a.len = bytes;
    a.fd_flags = O_RDWR | O_CLOEXEC;
    int heap = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
    if (heap >= 0) {
        int rc = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a);
        close(heap);
        if (!rc) {
            GstAllocator *alloc = gst_dmabuf_allocator_new();
            GstMemory *mem = gst_dmabuf_allocator_alloc(alloc, a.fd, a.len);
            gst_object_unref(alloc);
            if (mem) {
                auto *buf = gst_buffer_new();
                gst_buffer_append_memory(buf, mem);
                return buf;
            }
            close(a.fd);
        }
    }
#else
    (void)bytes;
#endif
    return nullptr;
}

GstFlowReturn prepare(GstBaseTransform *bt, GstBuffer *in, GstBuffer **out)
{
    if (!gst_base_transform_is_passthrough(bt) && state(bt).dst.mem == DXS_MEM_VNPU) {
        *out = gst_buffer_new();
        GST_BASE_TRANSFORM_GET_CLASS(bt)->copy_metadata(bt, in, *out);
        return GST_FLOW_OK;
    }
    if (gst_base_transform_is_passthrough(bt) || state(bt).dst.mem != DXS_MEM_DMABUF)
        return parent(bt)->prepare_output_buffer(bt, in, out);
    *out = linear_buffer(state(bt).dst.info.size);
    if (*out) {
        GST_BASE_TRANSFORM_GET_CLASS(bt)->copy_metadata(bt, in, *out);
        return GST_FLOW_OK;
    }
    GST_ELEMENT_ERROR(bt, RESOURCE, NO_SPACE_LEFT, ("DMABuf allocation failed"), (nullptr));
    return GST_FLOW_ERROR;
}

bool select_backend(GstBaseTransform *bt, mem_frame_t &m, uint32_t pitch, char *msg)
{
    Backend &b = state(bt);
    auto &f = m.f;
    auto key = mem_key(&m);
    if (b.dst.mem == DXS_MEM_VNPU &&
        (f.mem != DXS_MEM_VNPU || (b.device >= 0 && f.device != b.device))) {
        g_strlcpy(msg, "incompatible downstream V-NPU device", DXS_MSG_LEN);
        return false;
    }
    if (b.ctx && key == b.key && pitch == b.pitch)
        return true;
    b.clear();
    dxs_pre_cfg_t c{};
    c.width = b.dst.info.width;
    c.height = b.dst.info.height;
    c.row_stride = pitch;
    c.size = uint64_t(pitch) * c.height;
    c.log = GST_OBJECT(bt);
    c.device = -1;
    c.color = dxs_pre_color(b.dst.pix);
    const bool automatic = !strcmp(b.name, "auto");
    for (const char *name : {"rga", "gles", "vnpu", "libyuv"}) {
        if (b.map_input && automatic && strcmp(name, "libyuv"))
            continue;
        if (!automatic && strcmp(b.name, name))
            continue;
        const bool vnpu = !strcmp(name, "vnpu");
        if (automatic && vnpu && f.mem == DXS_MEM_VNPU && b.dst.mem != DXS_MEM_VNPU) {
            g_strlcpy(msg, "device frames for host output are converted on the CPU", DXS_MSG_LEN);
            continue;
        }
        if ((f.mem == DXS_MEM_VNPU) != vnpu) {
            if (!automatic)
                g_snprintf(msg, DXS_MSG_LEN, "%s needs %s input memory=%s format=%s", name,
                           vnpu ? "device" : "host", mem_name(f.mem), mem_pix_name(f.format));
            continue;
        }
        // Upload + readback is opt-in for host scaling.
        if (automatic && f.mem == DXS_MEM_CPU && f.fd[0] < 0 && strcmp(name, "libyuv"))
            continue;
        // RGA3 enlarging misses the bilinear reference (DEC-10), interp option or not
        if (automatic && !strcmp(name, "rga") && (c.width > f.width || c.height > f.height))
            continue;
        const auto *ops = lookup(name);
        const uint32_t kind = b.dst.mem == DXS_MEM_VNPU ? DXS_OUT_DEVICE : DXS_OUT_FRAME;
        if (!ops || !(ops->src_mems & DXS_MEM_BIT(f.mem)) || !(ops->dst_kinds & DXS_IN_BIT(kind)))
            continue;
        dxs_path_spec_t spec{};
        if ((ops->available && ops->available(0, msg)) || ops->probe(&f, &c, kind, msg) ||
            ops->create(&f, &c, kind, &b.ctx, &spec, msg)) {
            GST_DEBUG_OBJECT(bt, "backend refused: %s backend=%s", msg, name);
            continue;
        }
        b.ops = ops;
        b.kind = kind;
        b.key = key;
        b.pitch = pitch;
        GST_INFO_OBJECT(bt, "video backend=%s %s %ux%u -> %s %ux%u", name, mem_pix_name(f.format),
                        f.width, f.height, mem_pix_name(b.dst.pix), c.width, c.height);
        return true;
    }
    return false;
}

struct MappedOutput {
    GstVideoFrame frame{};
    bool mapped = false;
    ~MappedOutput()
    {
        if (mapped)
            gst_video_frame_unmap(&frame);
    }
};

struct ImportedFrame {
    mem_frame_t frame{};
    ~ImportedFrame()
    {
        mem_frame_release(&frame);
    }
};

bool valid_strides(const GstVideoFrame &v)
{
    for (guint i = 0; i < GST_VIDEO_FRAME_N_PLANES(&v); ++i) {
        const int64_t pitch =
            int64_t(GST_VIDEO_FRAME_COMP_WIDTH(&v, i)) * GST_VIDEO_FRAME_COMP_PSTRIDE(&v, i);
        if (GST_VIDEO_FRAME_PLANE_STRIDE(&v, i) < pitch)
            return false;
    }
    return true;
}

// Explicit GLES conversion can stage a host YUV source for the existing external-texture shader.
bool upload_yuv(Backend &b, mem_frame_t &m, mem_caps_t caps, char *msg)
{
    if (!b.upload)
        b.upload = linear_buffer(caps.info.size);
    GstVideoFrame stage{};
    if (!b.upload || !gst_video_frame_map(&stage, &caps.info, b.upload, GST_MAP_WRITE)) {
        g_strlcpy(msg, "cannot allocate or map GLES upload buffer", DXS_MSG_LEN);
        return false;
    }
    // From m.f, not m.vf: detiled SAND frames are CPU planes without a mapped GstVideoFrame.
    for (guint i = 0; i < GST_VIDEO_FRAME_N_PLANES(&stage); ++i) {
        auto *dst = static_cast<uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&stage, i));
        const size_t row = size_t(GST_VIDEO_FRAME_COMP_WIDTH(&stage, i)) *
                           GST_VIDEO_FRAME_COMP_PSTRIDE(&stage, i);
        for (int y = 0; y < GST_VIDEO_FRAME_COMP_HEIGHT(&stage, i); ++y)
            memcpy(dst + size_t(y) * GST_VIDEO_FRAME_PLANE_STRIDE(&stage, i),
                   m.f.data[i] + size_t(y) * m.f.stride[i], row);
    }
    gst_video_frame_unmap(&stage);
    mem_frame_release(&m);
    caps.mem = DXS_MEM_DMABUF;
    caps.sand = false;
    caps.modifier = 0;
    return mem_frame_import(b.upload, &caps, &m, msg);
}

// Only retry unsupported formats. A device error or a claimed relay must never be replayed.
GstFlowReturn run_frame(GstBaseTransform *bt, GstBuffer *in, dxs_in_buf_t &dst, uint32_t pitch,
                        char *msg)
{
    Backend &b = state(bt);
    const bool automatic = !strcmp(b.name, "auto");
    for (;;) {
        ImportedFrame input;
        auto &m = input.frame;
        auto caps = b.src;
        if (b.map_input)
            caps.mem = DXS_MEM_CPU;
        if (!mem_frame_import(in, &caps, &m, msg))
            break;
        if ((m.mapped && !valid_strides(m.vf)) || m.f.width != guint(caps.info.width) ||
            m.f.height != guint(caps.info.height)) {
            g_strlcpy(msg, "invalid input stride or frame size", DXS_MSG_LEN);
            return GST_FLOW_ERROR;
        }
        if (!strcmp(b.name, "gles") && m.f.mem == DXS_MEM_CPU && m.f.fd[0] < 0 &&
            m.f.format < DXS_PIX_RGB && b.dst.pix >= DXS_PIX_RGB && !upload_yuv(b, m, caps, msg))
            return GST_FLOW_ERROR;
        if (select_backend(bt, m, pitch, msg)) {
            dst.kind = b.kind;
            if (m.vnpu && !dxs_vnpu_memory_claim(m.vnpu)) {
                g_strlcpy(msg, "no device relay", DXS_MSG_LEN);
                return GST_FLOW_ERROR;
            }
            dxs_placement_t pl{};
            const int status = b.ops->run(b.ctx, &m.f, nullptr, nullptr, &dst, &pl, msg);
            if (status == DXS_OK)
                return GST_FLOW_OK;
            if (status != DXS_ERR_FORMAT || !automatic || b.ops == &dxs_pre_libyuv || m.vnpu)
                return GST_FLOW_ERROR;
            b.clear();
        }
        // Remapping may also let a forced backend read a linear layout. It does not
        // change the selected backend. Never interpret an unknown tiling as linear.
        if (b.map_input || m.vnpu || (m.f.mem == DXS_MEM_CPU && !automatic) ||
            (caps.modifier && !mem_is_sand(caps.modifier)))
            break;
        b.map_input = true;
    }
    // Frames already queued upstream keep the refused caps until the new caps event.
    if (automatic && b.src.mem != DXS_MEM_CPU && b.stale < kStaleFrames) {
        if (!b.refused.exchange(true)) {
            GST_ELEMENT_WARNING(bt, STREAM, FAILED, ("Requesting system memory: %s", msg),
                                ("dropping the incompatible frame"));
            gst_pad_push_event(bt->sinkpad, gst_event_new_reconfigure());
        }
        b.stale++;
        return GST_BASE_TRANSFORM_FLOW_DROPPED;
    }
    if (b.stale)
        g_snprintf(msg + strlen(msg), (gulong)(DXS_MSG_LEN - strlen(msg)),
                   ", upstream did not renegotiate frames=%u", b.stale);
    return GST_FLOW_ERROR;
}

GstFlowReturn transform(GstBaseTransform *bt, GstBuffer *in, GstBuffer *out) noexcept
{
    Backend &b = state(bt);
    const bool device = b.dst.mem == DXS_MEM_VNPU;
    MappedOutput v;
    dxs_dst_frame_t planes{};
    if (!device) {
        v.mapped = gst_video_frame_map(&v.frame, &b.dst.info, out, GST_MAP_WRITE);
        if (!v.mapped || !valid_strides(v.frame)) {
            GST_ELEMENT_ERROR(bt, RESOURCE, WRITE, ("Cannot map video output with valid strides"),
                              (nullptr));
            return GST_FLOW_ERROR;
        }
        for (guint i = 0; i < GST_VIDEO_FRAME_N_PLANES(&v.frame); i++) {
            planes.data[i] = static_cast<uint8_t *>(GST_VIDEO_FRAME_PLANE_DATA(&v.frame, i));
            planes.stride[i] = GST_VIDEO_FRAME_PLANE_STRIDE(&v.frame, i);
        }
    }
    dxs_device_output_t output{b.relays, nullptr};
    dxs_in_buf_t dst{};
    dst.data = planes.data[0];
    dst.slot = device ? static_cast<void *>(&output) : static_cast<void *>(&planes);
    dst.fd = -1;
    dst.size = uint64_t(planes.stride[0]) * b.dst.info.height;
    char msg[DXS_MSG_LEN] = "unsupported memory or pixel format";
    GstFlowReturn ret = GST_FLOW_ERROR;
    try {
        ret = run_frame(bt, in, dst, planes.stride[0], msg);
    } catch (const std::bad_alloc &) {
        g_strlcpy(msg, "frame allocation failed", sizeof msg);
    }
    if (output.memory)
        gst_buffer_append_memory(out, static_cast<GstMemory *>(output.memory));
    if (ret == GST_FLOW_ERROR)
        GST_ELEMENT_ERROR(bt, STREAM, FAILED, ("Video transform failed (%s): %s", b.name.load(), msg),
                          ("input=%s output=%s", mem_pix_name(b.src.pix), mem_pix_name(b.dst.pix)));
    return ret;
}
} // namespace

gboolean video_backend_query(GstBaseTransform *bt, GstPadDirection dir, GstQuery *q)
{
    return query(bt, dir, q);
}

bool video_input_info(const GstCaps *caps, GstVideoInfo *info)
{
    mem_caps_t mc;
    char msg[DXS_MSG_LEN]{};
    if (!mem_caps_parse(caps, &mc, msg))
        return false;
    *info = mc.info;
    return true;
}

void video_backend_init(GstBaseTransform *bt)
{
    g_object_set_data_full(G_OBJECT(bt), "dxs-video", new Backend,
                           [](gpointer p) { delete static_cast<Backend *>(p); });
}

void video_backend_class(GstBaseTransformClass *bc, guint property_id)
{
    const auto flags =
        static_cast<GParamFlags>(G_PARAM_READWRITE | GST_PARAM_MUTABLE_READY | G_PARAM_STATIC_STRINGS);
    g_object_class_install_property(
        G_OBJECT_CLASS(bc), property_id,
        g_param_spec_string("backend", "Backend",
                            "auto, libyuv, rga, gles or vnpu (explicit selection is strict)", "auto",
                            flags));
    bc->accept_caps = accept_caps;
    bc->stop = [](GstBaseTransform *bt) -> gboolean {
        state(bt).reset();
        return TRUE;
    };
    bc->start = [](GstBaseTransform *bt) -> gboolean {
        state(bt).refused = false;
        return TRUE;
    };
    bc->transform = transform;
    bc->set_caps = configure;
    bc->prepare_output_buffer = prepare;
    bc->propose_allocation = allocation;
    bc->query = query;
}

GstCaps *video_memory_caps(GstBaseTransform *bt, GstPadDirection dir, GstCaps *caps)
{
    auto &b = state(bt);
    GstCaps *result = gst_caps_new_empty();
    bool input = dir == GST_PAD_SRC;
    const bool dma = input ? (enabled(b, "gles") || enabled(b, "rga")) : heap_available();
    const bool vnpu = enabled(b, "vnpu", input ? DXS_OUT_FRAME : DXS_OUT_DEVICE);
    for (guint i = 0; i < gst_caps_get_size(caps); i++) {
        auto *s = gst_structure_copy(gst_caps_get_structure(caps, i));
        const char *fmt = gst_structure_get_string(s, "format");
        if (fmt && !strcmp(fmt, "NV12_128C8"))
            gst_structure_set(s, "format", G_TYPE_STRING, "NV12", nullptr);
        else if (fmt && !strcmp(fmt, "DMA_DRM")) {
            const char *fourcc = gst_structure_get_string(s, "drm-format");
            gst_structure_remove_field(s, "format");
            if (fourcc) {
                uint32_t pix;
                uint64_t mod;
                if (!mem_pix_from_drm(fourcc, &pix, &mod)) {
                    gst_structure_free(s);
                    continue;
                }
                gst_structure_set(s, "format", G_TYPE_STRING, mem_pix_name(pix), nullptr);
            }
            gst_structure_remove_field(s, "drm-format");
        }
        if (input && dxs_vnpu_caps_has_feature(caps, i)) {
            // Only another device frame can feed a device-output processor.
            if (vnpu)
                gst_caps_append_structure_full(result, s,
                                               gst_caps_features_new(DXS_VNPU_CAPS_FEATURE, nullptr));
            else
                gst_structure_free(s);
            continue;
        }
        // auto converts device frames on the device only for device output; host output is faster on the CPU.
        const bool automatic = !strcmp(b.name, "auto");
        const bool device = vnpu && (dxs_vnpu_caps_has_feature(caps, i) || (input && !automatic));
        if (device && automatic) {
            gst_caps_append_structure_full(result, s,
                                           gst_caps_features_new(DXS_VNPU_CAPS_FEATURE, nullptr));
            continue;
        }
        gst_caps_append_structure(result, s);
        if (dma)
            gst_caps_append_structure_full(result, gst_structure_copy(s),
                                           gst_caps_features_new("memory:DMABuf", nullptr));
        if (device && !automatic)
            gst_caps_append_structure_full(result, gst_structure_copy(s),
                                           gst_caps_features_new(DXS_VNPU_CAPS_FEATURE, nullptr));
        if (input && sand_enabled(b)) {
            auto *sand = gst_structure_copy(s);
            gst_structure_set(sand, "format", G_TYPE_STRING, "NV12", nullptr);
            if (gst_structure_can_intersect(s, sand)) {
                gst_structure_set(sand, "format", G_TYPE_STRING, "NV12_128C8", nullptr);
                gst_caps_append_structure(result, sand);
            } else {
                gst_structure_free(sand);
            }
        }
        if (input && dma) {
            auto *drm = gst_structure_copy(s);
            gst_structure_set(drm, "format", G_TYPE_STRING, "DMA_DRM", nullptr);
            gst_caps_append_structure_full(result, drm,
                                           gst_caps_features_new("memory:DMABuf", nullptr));
        }
    }
    gst_caps_unref(caps);
    auto *tmpl = gst_caps_from_string(input ? DXS_VIDEO_IN : DXS_VIDEO_OUT);
    auto *ret = gst_caps_intersect_full(result, tmpl, GST_CAPS_INTERSECT_FIRST);
    gst_caps_unref(tmpl);
    gst_caps_unref(result);
    return ret;
}

void video_backend_set(GstBaseTransform *bt, const GValue *v)
{
    GST_OBJECT_LOCK(bt);
    const bool mutable_ready =
        GST_STATE(bt) <= GST_STATE_READY && GST_STATE_PENDING(bt) <= GST_STATE_READY;
    GST_OBJECT_UNLOCK(bt);
    if (!mutable_ready)
        return;
    Backend &b = state(bt);
    const char *value = g_value_get_string(v);
    const char *selected = value ? "invalid" : "auto";
    for (const char *name : {"auto", "libyuv", "gles", "rga", "vnpu"})
        if (!g_strcmp0(value, name))
            selected = name;
    b.name = selected;
    b.refused = false;
    gst_base_transform_reconfigure_src(bt);
}

void video_backend_get(GstBaseTransform *bt, GValue *v)
{
    g_value_set_string(v, state(bt).name);
}
