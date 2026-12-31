/* SPDX-License-Identifier: MIT */
#include "core/nms.h"
#include <algorithm>

namespace dxpp {

float iou(const dxpp_rect_t &a, const dxpp_rect_t &b)
{
    float w = std::min(a.x2, b.x2) - std::max(a.x1, b.x1);
    float h = std::min(a.y2, b.y2) - std::max(a.y1, b.y1);
    if (w <= 0 || h <= 0)
        return 0;
    float inter = w * h;
    float uni = (a.x2 - a.x1) * (a.y2 - a.y1) + (b.x2 - b.x1) * (b.y2 - b.y1) - inter;
    return uni > 0 ? inter / uni : 0;
}

std::vector<Det> nms(std::vector<Det> dets, float thr)
{
    std::stable_sort(dets.begin(), dets.end(),
                     [](const Det &a, const Det &b) { return a.score > b.score; });
    std::vector<Det> keep;
    std::vector<bool> gone(dets.size(), false);
    for (size_t i = 0; i < dets.size(); i++) {
        if (gone[i])
            continue;
        keep.push_back(dets[i]);
        for (size_t j = i + 1; j < dets.size(); j++)
            if (!gone[j] && iou(dets[i].box, dets[j].box) > thr)
                gone[j] = true;
    }
    return keep;
}

}
