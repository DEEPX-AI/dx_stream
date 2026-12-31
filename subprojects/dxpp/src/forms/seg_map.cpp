/* SPDX-License-Identifier: MIT */
/* Class map [1,H,W] U8/U16 (argmax done in the model) -> an HxW segmentation map. */
#include <string>
#include "core/family.h"

namespace dxpp {
namespace {

const char *const kShape = "seg_map: need one U8/U16 class map [1,H,W]";

bool is_class_map(const dxpp_tensor_view_t &t)
{
    return (t.dtype == DXPP_DTYPE_U8 || t.dtype == DXPP_DTYPE_U16) && leading_ones(t, 2);
}

class SegMap : public Family {
public:
    SegMap(const dxpp_model_view_t &mi, const nlohmann::json &cfg)
    {
        cfg_check(cfg, "seg_map", {});
        require(mi.n_outputs == 1 && is_class_map(mi.outputs[0]), kShape);
    }

protected:
    void process(const dxpp_tensor_view_t *in, uint32_t n) override
    {
        require(n == 1 && is_class_map(in[0]), kShape);
        Rows r = rows_of(in[0]);
        bool wide = in[0].dtype == DXPP_DTYPE_U16;
        uint8_t *m = add_seg_map(r.c, r.n);
        for (uint32_t i = 0; i < r.n; i++)
            for (uint32_t j = 0; j < r.c; j++) {
                uint32_t v = wide ? ld_u16(r.at(i, j)) : *r.at(i, j);
                if (v > 255)
                    require(false, "seg_map: class id " + std::to_string(v) + " > 255");
                m[static_cast<size_t>(i) * r.c + j] = static_cast<uint8_t>(v);
            }
    }
};

}
}

DXPP_EXPORT const dxpp_postproc_t *dxpp_postproc_entry(void)
{
    return dxpp::plugin_of<dxpp::SegMap>();
}
