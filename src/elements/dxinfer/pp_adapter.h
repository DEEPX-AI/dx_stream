#pragma once
#include <vector>
#include <dxpp/dxpp_postproc.h>
#include "dxs_infer_ops.h"

struct pp_model_t {
    std::vector<dxpp_tensor_view_t> outputs;
    dxpp_model_view_t info;
};

/* Output descriptors (data NULL) and the input size (dxs_image_input). */
void pp_model_info(const dxs_model_info_t *mi, pp_model_t &m);

/* Views of the DONE outputs outs (mi->num_outputs). PPU outputs hold only the valid records. */
void pp_views(const dxs_model_info_t *mi, const dxs_out_view_t *outs,
              std::vector<dxpp_tensor_view_t> &v);
