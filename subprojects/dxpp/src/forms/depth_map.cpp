/* SPDX-License-Identifier: MIT */
/* Depth [1,1,H,W] F32 -> an HxW depth map, values as the model gives them. */
#include "core/family.h"

namespace dxpp {
namespace {

const char *const kShape = "depth_map: need one F32 [1,1,H,W] output";

bool is_depth(const dxpp_tensor_view_t &t)
{
    return t.dtype == DXPP_DTYPE_F32 && leading_ones(t, 2);
}

class DepthMap : public Family {
public:
    DepthMap(const dxpp_model_view_t &mi, const nlohmann::json &cfg)
    {
        cfg_check(cfg, "depth_map", {});
        require(mi.n_outputs == 1 && is_depth(mi.outputs[0]), kShape);
    }

protected:
    void process(const dxpp_tensor_view_t *in, uint32_t n) override
    {
        require(n == 1 && is_depth(in[0]), kShape);
        Rows r = rows_of(in[0]);
        float *d = add_depth_map(r.c, r.n);
        for (uint32_t i = 0; i < r.n; i++)
            for (uint32_t j = 0; j < r.c; j++)
                d[static_cast<size_t>(i) * r.c + j] = r.f(i, j);
    }
};

}
}

DXPP_EXPORT const dxpp_postproc_t *dxpp_postproc_entry(void)
{
    return dxpp::plugin_of<dxpp::DepthMap>();
}
