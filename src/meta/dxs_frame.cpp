#include <algorithm>
#include <cstddef>
#include <new>
#include <gst/video/video.h>
#include "dxs_meta_priv.h"

namespace {

enum { MAP_SEG, MAP_DEPTH, MAP_COUNT };

struct DxsFrameMeta {
    dxs_frame_t pub; /* must be first: starts with GstMeta */
    std::vector<std::unique_ptr<dxs_object_priv_t>> objects;
    dxs_map_t maps[MAP_COUNT];
    std::vector<dxs_attr_t> attrs;
    dxs_user_list_t user;
    dxs_tensor_list_t tensors;
    std::optional<std::string> source_id;
};

} // namespace

static_assert(sizeof(float) == 4, "float must be IEEE 754 binary32");
static_assert(offsetof(dxs_frame_t, stream_id) == sizeof(GstMeta) &&
                  offsetof(dxs_frame_t, flags) == sizeof(GstMeta) + 4,
              "dxs_frame_t layout");
DXS_PUB_FIRST(DxsFrameMeta);

#define FRAME(f) (reinterpret_cast<DxsFrameMeta *>(f))
#define CFRAME(f) (reinterpret_cast<const DxsFrameMeta *>(f))

GType dxs_frame_meta_api_get_type() noexcept
{
    dxs_meta_debug_init();
    static GType type = 0;
    static const gchar *tags[] = { GST_META_TAG_VIDEO_STR, GST_META_TAG_VIDEO_SIZE_STR, nullptr };
    if (g_once_init_enter(&type)) {
        GType t = gst_meta_api_type_register("DxsFrameMetaAPI", tags);
        g_once_init_leave(&type, t);
    }
    return type;
}

static gboolean frame_meta_init(GstMeta *meta, gpointer params, GstBuffer *buf) noexcept
{
    (void)params;
    (void)buf;
    /* GStreamer fills the GstMeta header before init; a new object does not keep it */
    const GstMeta hdr = *meta;
    DxsFrameMeta *m = new (static_cast<void *>(meta)) DxsFrameMeta();
    m->pub.meta = hdr;
    return TRUE;
}

static void frame_meta_clear(DxsFrameMeta *m)
{
    /* free objects first-to-last: user meta free_fn call order is observable */
    for (auto &o : m->objects)
        o.reset();
    m->objects.clear();
    for (int i = 0; i < MAP_COUNT; i++)
        dxs_map_clear(&m->maps[i]);
    m->attrs.clear();
    m->user.clear();
    m->tensors.clear();
    m->source_id.reset();
}

static void frame_meta_free(GstMeta *meta, GstBuffer *buf) noexcept
{
    (void)buf;
    DxsFrameMeta *m = reinterpret_cast<DxsFrameMeta *>(meta);
    frame_meta_clear(m);
    m->~DxsFrameMeta();
}

static void frame_meta_copy_into(DxsFrameMeta *d, const DxsFrameMeta *s, float sx, float sy)
{
    d->pub.stream_id = s->pub.stream_id;
    d->pub.flags = s->pub.flags;
    for (const auto &so : s->objects) {
        std::unique_ptr<dxs_object_priv_t> o(dxs_object_copy(so.get()));
        dxs_object_scale(o.get(), sx, sy);
        d->objects.push_back(std::move(o));
    }
    for (int i = 0; i < MAP_COUNT; i++) {
        dxs_map_copy(&d->maps[i], &s->maps[i]);
        dxs_rect_scale(&d->maps[i].area, sx, sy);
    }
    d->attrs = s->attrs;
    d->user = s->user; /* runs each item's copy func */
    d->tensors = s->tensors;
    d->source_id = s->source_id;
}

/* Same policy as GstVideoMeta: copy only full copies, rescale on video scale, drop otherwise. */
static gboolean frame_meta_transform(GstBuffer *dest, GstMeta *meta, GstBuffer *src,
                                     GQuark type, gpointer data) noexcept
{
    (void)src;
    float sx = 1.f, sy = 1.f;
    if (GST_VIDEO_META_TRANSFORM_IS_SCALE(type)) {
        GstVideoMetaTransform *t = static_cast<GstVideoMetaTransform *>(data);
        sx = static_cast<float>(GST_VIDEO_INFO_WIDTH(t->out_info)) /
             GST_VIDEO_INFO_WIDTH(t->in_info);
        sy = static_cast<float>(GST_VIDEO_INFO_HEIGHT(t->out_info)) /
             GST_VIDEO_INFO_HEIGHT(t->in_info);
    } else if (GST_META_TRANSFORM_IS_COPY(type)) {
        if (static_cast<GstMetaTransformCopy *>(data)->region)
            return TRUE;
    } else {
        return FALSE;
    }
    dxs_frame_t *df = dxs_buffer_get_or_add_frame_meta(dest);
    if (!df)
        return FALSE;
    DxsFrameMeta *d = FRAME(df);
    frame_meta_clear(d);
    gboolean ok = dxs_guard<gboolean>(FALSE, "frame meta transform", [&] {
        frame_meta_copy_into(d, reinterpret_cast<DxsFrameMeta *>(meta), sx, sy);
        return TRUE;
    });
    if (!ok && !GST_META_FLAG_IS_SET(&d->pub.meta, GST_META_FLAG_LOCKED))
        gst_buffer_remove_meta(dest, &d->pub.meta);
    return ok;
}

const GstMetaInfo *dxs_frame_meta_get_info() noexcept
{
    dxs_meta_debug_init();
    static const GstMetaInfo *info = nullptr;
    if (g_once_init_enter(&info)) {
        const GstMetaInfo *i = gst_meta_register(DXS_FRAME_META_API_TYPE, "DxsFrameMeta",
                                                 sizeof(DxsFrameMeta), frame_meta_init,
                                                 frame_meta_free, frame_meta_transform);
        g_once_init_leave(&info, i);
    }
    return info;
}

dxs_frame_t *dxs_buffer_get_frame_meta(GstBuffer *buf) noexcept
{
    g_return_val_if_fail(GST_IS_BUFFER(buf), nullptr);
    DxsFrameMeta *m =
        reinterpret_cast<DxsFrameMeta *>(gst_buffer_get_meta(buf, DXS_FRAME_META_API_TYPE));
    return m ? &m->pub : nullptr;
}

dxs_frame_t *dxs_buffer_get_or_add_frame_meta(GstBuffer *buf) noexcept
{
    dxs_frame_t *f = dxs_buffer_get_frame_meta(buf);
    if (f)
        return f;
    GstMeta *meta = gst_buffer_add_meta(buf, dxs_frame_meta_get_info(), nullptr);
    DxsFrameMeta *m = reinterpret_cast<DxsFrameMeta *>(meta);
    return m ? &m->pub : nullptr;
}

uint32_t dxs_frame_get_num_objects(const dxs_frame_t *f) noexcept
{
    g_return_val_if_fail(f != nullptr, 0);
    return static_cast<uint32_t>(CFRAME(f)->objects.size());
}

dxs_object_t *dxs_frame_get_object(const dxs_frame_t *f, uint32_t i) noexcept
{
    g_return_val_if_fail(f != nullptr, nullptr);
    const auto &a = CFRAME(f)->objects;
    return i < a.size() ? &a[i]->pub : nullptr;
}

dxs_object_t *dxs_frame_add_object(dxs_frame_t *f) noexcept
{
    g_return_val_if_fail(f != nullptr, nullptr);
    return dxs_guard<dxs_object_t *>(nullptr, "dxs_frame_add_object", [f] {
        std::unique_ptr<dxs_object_priv_t> o(dxs_object_new());
        dxs_object_t *pub = &o->pub;
        FRAME(f)->objects.push_back(std::move(o));
        return pub;
    });
}

bool dxs_frame_remove_object(dxs_frame_t *f, dxs_object_t *o) noexcept
{
    g_return_val_if_fail(f != nullptr && o != nullptr, false);
    auto &a = FRAME(f)->objects;
    auto it = std::find_if(a.begin(), a.end(), [o](const std::unique_ptr<dxs_object_priv_t> &p) {
        return &p->pub == o;
    });
    if (it == a.end())
        return false;
    a.erase(it);
    return true;
}

bool dxs_frame_merge_objects(dxs_frame_t *dst, const dxs_frame_t *src) noexcept
{
    g_return_val_if_fail(dst != nullptr && src != nullptr && dst != src, false);
    return dxs_guard(false, "dxs_frame_merge_objects", [dst, src] {
        auto &d = FRAME(dst)->objects;
        const auto &s = CFRAME(src)->objects;
        size_t n = d.size(); /* do not match against objects appended below */
        for (size_t i = 0; i < s.size(); i++) {
            const dxs_object_priv_t *so = s[i].get();
            size_t j = 0;
            while (j < n && d[j]->id != so->id)
                j++;
            if (j < n) {
                dxs_object_merge(d[j].get(), so);
            } else {
                std::unique_ptr<dxs_object_priv_t> o(dxs_object_copy(so));
                d.push_back(std::move(o));
            }
        }
        dxs_attr_union(&FRAME(dst)->attrs, CFRAME(src)->attrs);
        dxs_user_list_union(&FRAME(dst)->user, CFRAME(src)->user);
        dxs_tensor_list_union(&FRAME(dst)->tensors, CFRAME(src)->tensors);
        dst->flags |= src->flags;
        if (!FRAME(dst)->source_id)
            FRAME(dst)->source_id = CFRAME(src)->source_id;
        return true;
    });
}

bool dxs_frame_set_source_id(dxs_frame_t *f, const char *source_id) noexcept
{
    g_return_val_if_fail(f != nullptr, false);
    return dxs_guard(false, "dxs_frame_set_source_id", [f, source_id] {
        if (source_id && *source_id)
            FRAME(f)->source_id = source_id;
        else
            FRAME(f)->source_id.reset();
        return true;
    });
}

const char *dxs_frame_get_source_id(const dxs_frame_t *f) noexcept
{
    g_return_val_if_fail(f != nullptr, nullptr);
    const auto &s = CFRAME(f)->source_id;
    return s ? s->c_str() : nullptr;
}

bool dxs_frame_add_attribute(dxs_frame_t *f, uint32_t inference_id, int32_t label, float score,
                             const char *name) noexcept
{
    g_return_val_if_fail(f != nullptr, false);
    return dxs_attr_add(&FRAME(f)->attrs, inference_id, label, score, name);
}

uint32_t dxs_frame_get_num_attributes(const dxs_frame_t *f) noexcept
{
    g_return_val_if_fail(f != nullptr, 0);
    return static_cast<uint32_t>(CFRAME(f)->attrs.size());
}

bool dxs_frame_get_attribute(const dxs_frame_t *f, uint32_t i, uint32_t *inference_id,
                             int32_t *label, float *score, const char **name) noexcept
{
    g_return_val_if_fail(f != nullptr, false);
    return dxs_attr_get(CFRAME(f)->attrs, i, inference_id, label, score, name);
}

static bool set_map(dxs_frame_t *f, int kind, const void *data, uint32_t elem,
                    uint32_t width, uint32_t height, dxs_rect_t area)
{
    g_return_val_if_fail(f != nullptr, false);
    dxs_map_t *m = &FRAME(f)->maps[kind];
    if (!dxs_map_set(m, data, width, height, elem))
        return false;
    m->area = area;
    return true;
}

static const void *get_map(const dxs_frame_t *f, int kind,
                           uint32_t *width, uint32_t *height, dxs_rect_t *area)
{
    g_return_val_if_fail(f != nullptr, nullptr);
    const dxs_map_t *m = &CFRAME(f)->maps[kind];
    if (width)
        *width = m->width;
    if (height)
        *height = m->height;
    if (area)
        *area = m->area;
    return m->data.empty() ? nullptr : m->data.data();
}

bool dxs_frame_set_seg_map(dxs_frame_t *f, const uint8_t *data,
                           uint32_t width, uint32_t height, dxs_rect_t area) noexcept
{
    return set_map(f, MAP_SEG, data, sizeof(uint8_t), width, height, area);
}

const uint8_t *dxs_frame_get_seg_map(const dxs_frame_t *f,
                                     uint32_t *width, uint32_t *height, dxs_rect_t *area) noexcept
{
    return static_cast<const uint8_t *>(get_map(f, MAP_SEG, width, height, area));
}

bool dxs_frame_set_depth_map(dxs_frame_t *f, const float *data,
                             uint32_t width, uint32_t height, dxs_rect_t area) noexcept
{
    return set_map(f, MAP_DEPTH, data, sizeof(float), width, height, area);
}

const float *dxs_frame_get_depth_map(const dxs_frame_t *f,
                                     uint32_t *width, uint32_t *height, dxs_rect_t *area) noexcept
{
    return static_cast<const float *>(get_map(f, MAP_DEPTH, width, height, area));
}

bool dxs_frame_add_user_meta(dxs_frame_t *f, uint32_t type, gpointer data,
                             GBoxedCopyFunc copy, GDestroyNotify free_fn) noexcept
{
    g_return_val_if_fail(f != nullptr && data != nullptr, false);
    return dxs_guard(false, "dxs_frame_add_user_meta", [&] {
        dxs_user_list_add(&FRAME(f)->user, type, data, copy, free_fn);
        return true;
    });
}

uint32_t dxs_frame_get_num_user_meta(const dxs_frame_t *f) noexcept
{
    g_return_val_if_fail(f != nullptr, 0);
    return static_cast<uint32_t>(CFRAME(f)->user.items.size());
}

gpointer dxs_frame_get_user_meta(const dxs_frame_t *f, uint32_t i, uint32_t *type) noexcept
{
    g_return_val_if_fail(f != nullptr, nullptr);
    return dxs_user_list_get(CFRAME(f)->user, i, type);
}

bool dxs_frame_add_tensor(dxs_frame_t *f, uint32_t inference_id, const char *name, uint32_t dtype,
                          const uint32_t *dims, uint32_t rank, const void *data,
                          size_t size) noexcept
{
    g_return_val_if_fail(f != nullptr, false);
    return dxs_tensor_list_add(&FRAME(f)->tensors, inference_id, name, dtype, dims, rank, data,
                               size);
}

uint32_t dxs_frame_get_num_tensors(const dxs_frame_t *f, uint32_t inference_id) noexcept
{
    g_return_val_if_fail(f != nullptr, 0);
    uint32_t n = 0;
    dxs_tensor_list_get(CFRAME(f)->tensors, inference_id, 0, &n);
    return n;
}

const dxs_tensor_t *dxs_frame_get_tensor(const dxs_frame_t *f, uint32_t inference_id,
                                         uint32_t i) noexcept
{
    g_return_val_if_fail(f != nullptr, nullptr);
    return dxs_tensor_list_get(CFRAME(f)->tensors, inference_id, i, nullptr);
}
