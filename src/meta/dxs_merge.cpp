#include <cstring>
#include "dxs_meta_priv.h"

static bool rect_empty(const dxs_rect_t *r)
{
    return r->x1 == 0.f && r->y1 == 0.f && r->x2 == 0.f && r->y2 == 0.f;
}

static bool has_feature(const std::vector<dxs_feature_t> &a, uint32_t id)
{
    for (const dxs_feature_t &f : a)
        if (f.id == id)
            return true;
    return false;
}

void dxs_object_merge(dxs_object_priv_t *d, const dxs_object_priv_t *s)
{
    if (rect_empty(&d->pub.box))
        d->pub.box = s->pub.box;
    if (d->pub.confidence == 0.f)
        d->pub.confidence = s->pub.confidence;
    if (d->pub.label == DXS_LABEL_NONE)
        d->pub.label = s->pub.label;
    if (d->pub.track_id == DXS_TRACK_ID_NONE)
        d->pub.track_id = s->pub.track_id;
    if (d->pub.inference_id == 0)
        d->pub.inference_id = s->pub.inference_id;
    d->pub.flags |= s->pub.flags;
    if (!d->label_name)
        d->label_name = s->label_name;
    if (d->kpts.empty() && !s->kpts.empty())
        d->kpts = s->kpts;
    if (!d->has_obb && s->has_obb) {
        d->has_obb = true;
        std::memcpy(d->obb, s->obb, sizeof(d->obb));
    }
    for (const dxs_feature_t &f : s->features) {
        if (has_feature(d->features, f.id))
            continue;
        d->features.push_back(f);
    }
    if (d->mask.data.empty() && !s->mask.data.empty())
        dxs_map_copy(&d->mask, &s->mask);
    dxs_attr_union(&d->attrs, s->attrs);
    dxs_user_list_union(&d->user, s->user);
    dxs_tensor_list_union(&d->tensors, s->tensors);
}
