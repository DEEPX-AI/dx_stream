#include <atomic>
#include "dxs_meta_priv.h"

uint64_t dxs_meta_next_uid() noexcept
{
    static std::atomic<uint64_t> id{ 0 };
    return ++id;
}

/* Throws std::bad_alloc; callers must guard. */
dxs_object_priv_t *dxs_object_new()
{
    dxs_object_priv_t *o = new dxs_object_priv_t();
    o->id = dxs_meta_next_uid();
    o->pub.label = DXS_LABEL_NONE;
    return o;
}

/* Member-wise deep copy; user meta goes through each item's copy func. */
dxs_object_priv_t *dxs_object_copy(const dxs_object_priv_t *src)
{
    return new dxs_object_priv_t(*src);
}

/* OBB w/h scaled per axis: approximate when sx != sy. */
void dxs_object_scale(dxs_object_priv_t *o, float sx, float sy)
{
    dxs_rect_scale(&o->pub.box, sx, sy);
    dxs_points_scale(o->kpts.data(), static_cast<uint32_t>(o->kpts.size()), sx, sy);
    if (o->has_obb) {
        o->obb[0] *= sx;
        o->obb[1] *= sy;
        o->obb[2] *= sx;
        o->obb[3] *= sy;
    }
}

bool dxs_object_add_tensor(dxs_object_t *o, uint32_t inference_id, const char *name,
                           uint32_t dtype, const uint32_t *dims, uint32_t rank, const void *data,
                           size_t size) noexcept
{
    g_return_val_if_fail(o != nullptr, false);
    return dxs_tensor_list_add(&OBJ(o)->tensors, inference_id, name, dtype, dims, rank, data, size);
}

uint32_t dxs_object_get_num_tensors(const dxs_object_t *o, uint32_t inference_id) noexcept
{
    g_return_val_if_fail(o != nullptr, 0);
    uint32_t n = 0;
    dxs_tensor_list_get(COBJ(o)->tensors, inference_id, 0, &n);
    return n;
}

const dxs_tensor_t *dxs_object_get_tensor(const dxs_object_t *o, uint32_t inference_id,
                                          uint32_t i) noexcept
{
    g_return_val_if_fail(o != nullptr, nullptr);
    return dxs_tensor_list_get(COBJ(o)->tensors, inference_id, i, nullptr);
}
