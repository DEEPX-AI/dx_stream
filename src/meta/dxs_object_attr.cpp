#include <cstring>
#include "dxs_meta_priv.h"

bool dxs_object_set_label_name(dxs_object_t *o, const char *name) noexcept
{
    g_return_val_if_fail(o != nullptr, false);
    return dxs_guard(false, "dxs_object_set_label_name", [o, name] {
        if (name)
            OBJ(o)->label_name = name;
        else
            OBJ(o)->label_name.reset();
        return true;
    });
}

const char *dxs_object_get_label_name(const dxs_object_t *o) noexcept
{
    g_return_val_if_fail(o != nullptr, nullptr);
    return COBJ(o)->label_name ? COBJ(o)->label_name->c_str() : nullptr;
}

bool dxs_object_set_keypoints(dxs_object_t *o, const dxs_point_t *pts, uint32_t n) noexcept
{
    g_return_val_if_fail(o != nullptr && (pts != nullptr || n == 0), false);
    return dxs_guard(false, "dxs_object_set_keypoints", [o, pts, n] {
        OBJ(o)->kpts = std::vector<dxs_point_t>(pts, pts + n);
        return true;
    });
}

const dxs_point_t *dxs_object_get_keypoints(const dxs_object_t *o, uint32_t *n) noexcept
{
    g_return_val_if_fail(o != nullptr, nullptr);
    if (n)
        *n = static_cast<uint32_t>(COBJ(o)->kpts.size());
    return COBJ(o)->kpts.empty() ? nullptr : COBJ(o)->kpts.data();
}

bool dxs_object_set_obb(dxs_object_t *o, float cx, float cy, float w, float h,
                        float angle) noexcept
{
    g_return_val_if_fail(o != nullptr, false);
    OBJ(o)->has_obb = true;
    float v[5] = { cx, cy, w, h, angle };
    std::memcpy(OBJ(o)->obb, v, sizeof(v));
    return true;
}

bool dxs_object_get_obb(const dxs_object_t *o, float *cx, float *cy, float *w, float *h,
                        float *angle) noexcept
{
    g_return_val_if_fail(o != nullptr, false);
    const dxs_object_priv_t *p = COBJ(o);
    if (!p->has_obb)
        return false;
    if (cx)
        *cx = p->obb[0];
    if (cy)
        *cy = p->obb[1];
    if (w)
        *w = p->obb[2];
    if (h)
        *h = p->obb[3];
    if (angle)
        *angle = p->obb[4];
    return true;
}

bool dxs_object_set_feature(dxs_object_t *o, uint32_t inference_id, const float *v,
                            uint32_t n) noexcept
{
    g_return_val_if_fail(o != nullptr && v != nullptr && n > 0, false);
    return dxs_guard(false, "dxs_object_set_feature", [&] {
        dxs_object_priv_t *p = OBJ(o);
        dxs_feature_t nf{ inference_id, std::vector<float>(v, v + n) };
        p->features.reserve(p->features.size() + 1);
        for (size_t i = 0; i < p->features.size(); i++) {
            if (p->features[i].id == inference_id) {
                p->features.erase(p->features.begin() + i);
                break;
            }
        }
        p->features.push_back(std::move(nf));
        return true;
    });
}

uint32_t dxs_object_get_num_features(const dxs_object_t *o) noexcept
{
    g_return_val_if_fail(o != nullptr, 0);
    return static_cast<uint32_t>(COBJ(o)->features.size());
}

const float *dxs_object_get_feature_at(const dxs_object_t *o, uint32_t i,
                                       uint32_t *inference_id, uint32_t *n) noexcept
{
    g_return_val_if_fail(o != nullptr, nullptr);
    const auto &fs = COBJ(o)->features;
    if (i >= fs.size()) {
        if (n)
            *n = 0;
        return nullptr;
    }
    if (inference_id)
        *inference_id = fs[i].id;
    if (n)
        *n = static_cast<uint32_t>(fs[i].v.size());
    return fs[i].v.data();
}

const float *dxs_object_get_feature(const dxs_object_t *o, uint32_t inference_id,
                                    uint32_t *n) noexcept
{
    g_return_val_if_fail(o != nullptr, nullptr);
    const dxs_object_priv_t *p = COBJ(o);
    for (const dxs_feature_t &f : p->features) {
        if (f.id == inference_id) {
            if (n)
                *n = static_cast<uint32_t>(f.v.size());
            return f.v.data();
        }
    }
    if (n)
        *n = 0;
    return nullptr;
}

bool dxs_object_set_mask(dxs_object_t *o, const uint8_t *data, uint32_t width,
                         uint32_t height) noexcept
{
    g_return_val_if_fail(o != nullptr, false);
    return dxs_map_set(&OBJ(o)->mask, data, width, height, 1);
}

const uint8_t *dxs_object_get_mask(const dxs_object_t *o, uint32_t *width,
                                   uint32_t *height) noexcept
{
    g_return_val_if_fail(o != nullptr, nullptr);
    const dxs_map_t *m = &COBJ(o)->mask;
    if (width)
        *width = m->width;
    if (height)
        *height = m->height;
    return m->data.empty() ? nullptr : m->data.data();
}
