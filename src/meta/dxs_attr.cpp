#include "dxs_meta_priv.h"

bool dxs_attr_add(std::vector<dxs_attr_t> *v, uint32_t inference_id, int32_t label, float score,
                  const char *name) noexcept
{
    return dxs_guard(false, "dxs_attr_add", [&] {
        dxs_attr_t a{ dxs_meta_next_uid(), inference_id, label, score, std::nullopt };
        if (name)
            a.name = name;
        v->push_back(std::move(a));
        return true;
    });
}

bool dxs_attr_get(const std::vector<dxs_attr_t> &v, uint32_t i, uint32_t *inference_id,
                  int32_t *label, float *score, const char **name) noexcept
{
    if (i >= v.size())
        return false;
    const dxs_attr_t &a = v[i];
    if (inference_id)
        *inference_id = a.inference_id;
    if (label)
        *label = a.label;
    if (score)
        *score = a.score;
    if (name)
        *name = a.name ? a.name->c_str() : nullptr;
    return true;
}

void dxs_attr_union(std::vector<dxs_attr_t> *dst, const std::vector<dxs_attr_t> &src)
{
    for (const dxs_attr_t &a : src)
        if (!dxs_has_uid(*dst, a.uid, [](const dxs_attr_t &x) { return x.uid; }))
            dst->push_back(a);
}

bool dxs_object_add_attribute(dxs_object_t *o, uint32_t inference_id, int32_t label, float score,
                              const char *name) noexcept
{
    g_return_val_if_fail(o != nullptr, false);
    return dxs_attr_add(&OBJ(o)->attrs, inference_id, label, score, name);
}

uint32_t dxs_object_get_num_attributes(const dxs_object_t *o) noexcept
{
    g_return_val_if_fail(o != nullptr, 0);
    return static_cast<uint32_t>(COBJ(o)->attrs.size());
}

bool dxs_object_get_attribute(const dxs_object_t *o, uint32_t i, uint32_t *inference_id,
                              int32_t *label, float *score, const char **name) noexcept
{
    g_return_val_if_fail(o != nullptr, false);
    return dxs_attr_get(COBJ(o)->attrs, i, inference_id, label, score, name);
}
