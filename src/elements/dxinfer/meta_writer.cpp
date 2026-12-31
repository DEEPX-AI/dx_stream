#include "meta_writer.h"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <vector>

namespace {

struct Inverse {
    double sx, sy, ox, oy, x0, y0, x1, y1;

    Inverse(const dxs_placement_t &p)
        : sx(p.dst.w > 0 ? static_cast<double>(p.src.w) / p.dst.w : 1),
          sy(p.dst.h > 0 ? static_cast<double>(p.src.h) / p.dst.h : 1),
          ox(p.src.x - p.dst.x * sx), oy(p.src.y - p.dst.y * sy), x0(p.src.x), y0(p.src.y),
          x1(p.src.x + p.src.w), y1(p.src.y + p.src.h)
    {
    }
    float x(float u) const { return static_cast<float>(ox + u * sx); }
    float y(float v) const { return static_cast<float>(oy + v * sy); }
    float cx(float u) const { return static_cast<float>(std::clamp(ox + u * sx, x0, x1)); }
    float cy(float v) const { return static_cast<float>(std::clamp(oy + v * sy, y0, y1)); }
};

/* User meta has no size: it is kept in a header in front of the bytes the user sees. */
struct ExtraHdr {
    alignas(std::max_align_t) size_t size;
};

gpointer extra_dup(const void *src, size_t n)
{
    auto *h = static_cast<ExtraHdr *>(g_malloc(sizeof(ExtraHdr) + n));
    h->size = n;
    std::memcpy(h + 1, src, n);
    return h + 1;
}

gpointer extra_copy(gpointer d)
{
    return extra_dup(d, (static_cast<ExtraHdr *>(d) - 1)->size);
}

void extra_free(gpointer d)
{
    g_free(static_cast<ExtraHdr *>(d) - 1);
}

bool add_extra(uint32_t type, uint32_t size, const void *extra, dxs_frame_t *f, dxs_object_t *o)
{
    if (!type || !size)
        return true;
    gpointer d = extra_dup(extra, size);
    if (o ? dxs_object_add_user_meta(o, type, d, extra_copy, extra_free)
          : dxs_frame_add_user_meta(f, type, d, extra_copy, extra_free))
        return true;
    extra_free(d);
    return false;
}

const char *label_name(const dxpp_result_view_t *r, int32_t label)
{
    return label >= 0 && static_cast<uint32_t>(label) < r->n_labels ? r->labels[label] : nullptr;
}

bool write_object(const dxpp_result_view_t *r, const dxpp_object_view_t &s, const Inverse &inv,
                  uint32_t inference_id, dxs_object_t *o)
{
    o->box = { inv.cx(s.box.x1), inv.cy(s.box.y1), inv.cx(s.box.x2), inv.cy(s.box.y2) };
    o->confidence = s.score;
    o->label = s.label;
    o->inference_id = inference_id;
    bool ok = dxs_object_set_label_name(o, label_name(r, s.label));
    if (s.n_kpts) {
        std::vector<dxs_point_t> pts(s.n_kpts);
        for (uint32_t i = 0; i < s.n_kpts; i++)
            pts[i] = { inv.cx(s.kpts[i].x), inv.cy(s.kpts[i].y), s.kpts[i].z, s.kpts[i].score };
        ok &= dxs_object_set_keypoints(o, pts.data(), s.n_kpts);
    }
    if (s.obb)
        ok &= dxs_object_set_obb(o, inv.x(s.obb[0]), inv.y(s.obb[1]),
                                 static_cast<float>(s.obb[2] * inv.sx),
                                 static_cast<float>(s.obb[3] * inv.sy), s.obb[4]);
    if (s.mask) {
        const dxpp_map_view_t &m = *s.mask;
        std::vector<uint8_t> px(static_cast<size_t>(m.w) * m.h);
        for (uint32_t y = 0; y < m.h; y++)
            std::copy_n(static_cast<const uint8_t *>(m.data) + static_cast<size_t>(y) * m.stride,
                        m.w, px.data() + static_cast<size_t>(y) * m.w);
        ok &= dxs_object_set_mask(o, px.data(), m.w, m.h);
    }
    if (s.n_feat)
        ok &= dxs_object_set_feature(o, inference_id, s.feat, s.n_feat);
    ok &= add_extra(s.extra_type, s.extra_size, s.extra, nullptr, o);
    return ok;
}

/* Adds all classifications to the frame (o == NULL) or o. */
unsigned write_attributes(const dxpp_result_view_t *r, uint32_t inference_id, dxs_frame_t *f,
                          dxs_object_t *o)
{
    if (!r->n_cls)
        return 0;
    unsigned warn = 0;
    const uint32_t n = o ? dxs_object_get_num_attributes(o) : dxs_frame_get_num_attributes(f);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t id = 0;
        if (o ? dxs_object_get_attribute(o, i, &id, nullptr, nullptr, nullptr)
              : dxs_frame_get_attribute(f, i, &id, nullptr, nullptr, nullptr))
            if (id == inference_id)
                warn = PP_WARN_DUP_ID;
    }
    bool ok = true;
    for (uint32_t i = 0; i < r->n_cls; i++) {
        const char *name = label_name(r, r->cls_label[i]);
        ok &= o ? dxs_object_add_attribute(o, inference_id, r->cls_label[i], r->cls_score[i], name)
                : dxs_frame_add_attribute(f, inference_id, r->cls_label[i], r->cls_score[i], name);
    }
    return warn | (ok ? 0 : PP_WARN_META_FAILED);
}

bool write_map(const dxpp_map_view_t &m, const dxs_rect_t &area, dxs_frame_t *f)
{
    size_t elem = m.kind == DXPP_MAP_DEPTH ? sizeof(float) : 1;
    std::vector<uint8_t> px(static_cast<size_t>(m.w) * m.h * elem);
    for (uint32_t y = 0; y < m.h; y++)
        std::copy_n(static_cast<const uint8_t *>(m.data) + static_cast<size_t>(y) * m.stride,
                    m.w * elem, px.data() + static_cast<size_t>(y) * m.w * elem);
    if (m.kind == DXPP_MAP_DEPTH)
        return dxs_frame_set_depth_map(f, reinterpret_cast<const float *>(px.data()), m.w, m.h,
                                       area);
    return dxs_frame_set_seg_map(f, px.data(), m.w, m.h, area);
}

}

unsigned pp_write(const dxpp_result_view_t *r, const dxs_placement_t *pl, uint32_t in_w,
                  uint32_t in_h, uint32_t inference_id, dxs_frame_t *frame, dxs_object_t *obj)
{
    const int iw = static_cast<int>(in_w), ih = static_cast<int>(in_h);
    const dxs_placement_t id = { { 0, 0, iw, ih }, { 0, 0, iw, ih } };
    const Inverse inv(pl ? *pl : id);
    unsigned warn = 0;
    bool ok = true;

    for (uint32_t i = 0; i < r->n_objects; i++) {
        dxs_object_t *o = dxs_frame_add_object(frame);
        ok &= o && write_object(r, r->objects[i], inv, inference_id, o);
    }
    warn |= write_attributes(r, inference_id, frame, obj);
    ok &= add_extra(r->extra_type, r->extra_size, r->extra, frame, obj);

    if (obj) {
        if (r->n_maps)
            warn |= PP_WARN_MAPS_IGNORED;
        if (r->n_feat)
            ok &= dxs_object_set_feature(obj, inference_id, r->feat, r->n_feat);
        return warn | (ok ? 0 : PP_WARN_META_FAILED);
    }

    const dxs_rect_t area = { inv.x(0), inv.y(0), inv.x(static_cast<float>(in_w)),
                              inv.y(static_cast<float>(in_h)) };
    for (uint32_t i = 0; i < r->n_maps; i++) {
        if (r->maps[i].kind == DXPP_MAP_MASK)
            warn |= PP_WARN_FRAME_MASK;
        else
            ok &= write_map(r->maps[i], area, frame);
    }
    if (r->n_feat)
        warn |= PP_WARN_FRAME_FEATURE;
    return warn | (ok ? 0 : PP_WARN_META_FAILED);
}
