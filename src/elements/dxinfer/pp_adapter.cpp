#include "pp_adapter.h"
#include <cstddef>
#include <cstring>

static_assert(DXPP_MAX_RANK == DXS_TENSOR_MAX_RANK);
/* dtype is copied as is */
#define SAME(t) (+DXPP_DTYPE_##t == +DXS_DTYPE_##t)
static_assert(SAME(F32) && SAME(U8) && SAME(I8) && SAME(U16) && SAME(I16) && SAME(I32) &&
              SAME(I64) && SAME(U32) && SAME(U64) && SAME(BBOX) && SAME(FACE) && SAME(POSE) &&
              SAME(F16));
#undef SAME
/* dxs_object_view_t is the same-layout copy for preprocess .so */
static_assert(sizeof(dxs_object_view_t) == sizeof(dxpp_object_view_t) &&
              offsetof(dxs_object_view_t, extra) == offsetof(dxpp_object_view_t, extra));

static bool is_ppu(uint32_t dtype)
{
    return dtype == DXS_DTYPE_BBOX || dtype == DXS_DTYPE_FACE || dtype == DXS_DTYPE_POSE;
}

static dxpp_tensor_view_t view(const dxs_tensor_desc_t &d, const void *data)
{
    dxpp_tensor_view_t t = {};
    t.name = d.name;
    t.data = data;
    t.dtype = d.dtype;
    t.rank = d.rank;
    std::memcpy(t.dims, d.dims, sizeof t.dims);
    std::memcpy(t.strides, d.strides, sizeof t.strides);
    return t;
}

void pp_model_info(const dxs_model_info_t *mi, pp_model_t &m)
{
    const dxs_tensor_desc_t &in = mi->inputs[0];
    m.outputs.resize(mi->num_outputs);
    for (uint32_t k = 0; k < mi->num_outputs; k++)
        m.outputs[k] = view(mi->outputs[k], nullptr);
    m.info = {};
    m.info.struct_size = sizeof m.info;
    dxs_image_input_t im;
    if (dxs_image_input(&in, &im)) {
        m.info.in_w = im.w;
        m.info.in_h = im.h;
    } else {
        m.info.in_w = in.rank == 4 ? in.dims[2] : 0;
        m.info.in_h = in.rank == 4 ? in.dims[1] : 0;
    }
    m.info.n_outputs = mi->num_outputs;
    m.info.outputs = m.outputs.data();
}

void pp_views(const dxs_model_info_t *mi, const dxs_out_view_t *outs,
              std::vector<dxpp_tensor_view_t> &v)
{
    v.resize(mi->num_outputs);
    for (uint32_t k = 0; k < mi->num_outputs; k++) {
        const dxs_tensor_desc_t &d = mi->outputs[k];
        v[k] = view(d, outs[k].data);
        if (is_ppu(d.dtype) && d.rank && d.elem_size)
            v[k].dims[d.rank - 1] = static_cast<uint32_t>(outs[k].bytes / d.elem_size);
    }
}
