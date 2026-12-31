/* SPDX-License-Identifier: MIT */
#include "core/labels.h"
#include <iterator>
#include "core/coco.h"
#include "core/imagenet.h"
#include "core/tensor.h"

namespace dxpp {
namespace {

const char *const kVocLabels[20] = {
    "aeroplane", "bicycle", "bird",  "boat",        "bottle", "bus",         "car",
    "cat",       "chair",   "cow",   "diningtable", "dog",    "horse",       "motorbike",
    "person",    "pottedplant", "sheep", "sofa",    "train",  "tvmonitor",
};

}

void Labels::load(const nlohmann::json &cfg, const char *form, uint32_t n)
{
    own_.clear();
    ptrs_.clear();
    auto it = cfg.find("labels");
    if (it == cfg.end())
        return;
    const std::string f(form);
    if (it->is_string()) {
        const std::string s = it->get<std::string>();
        if (s == "voc")
            ptrs_.assign(std::begin(kVocLabels), std::end(kVocLabels));
        else if (s == "coco")
            ptrs_.assign(std::begin(kCocoLabels), std::end(kCocoLabels));
        else if (s == "imagenet")
            ptrs_.assign(std::begin(kImagenetLabels), std::end(kImagenetLabels));
        else
            require(false, f + ": labels must be voc, coco, imagenet or a list, not '" + s + "'");
    } else {
        require(it->is_array(), f + ": labels must be voc, coco, imagenet or a list");
        for (const auto &v : *it) {
            require(v.is_string(), f + ": labels list must hold strings");
            own_.push_back(v.get<std::string>());
        }
        for (const std::string &s : own_)
            ptrs_.push_back(s.c_str());
    }
    require(n == 0 || size() == n, f + ": labels has " + std::to_string(size()) +
                                       " names, model has " + std::to_string(n) + " classes");
}

}
