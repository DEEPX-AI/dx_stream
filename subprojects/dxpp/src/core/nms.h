/* SPDX-License-Identifier: MIT */
#pragma once
#include <cstdint>
#include <vector>
#include <dxpp/dxpp_types.h>

namespace dxpp {

struct Det {
    dxpp_rect_t box;
    float score;
    int32_t label;
    uint32_t aux;
};

float iou(const dxpp_rect_t &a, const dxpp_rect_t &b);
std::vector<Det> nms(std::vector<Det> dets, float thr);

}
