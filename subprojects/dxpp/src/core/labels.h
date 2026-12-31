/* SPDX-License-Identifier: MIT */
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace dxpp {

/* the "labels" param: "voc", "coco", "imagenet" or a list of names */
class Labels {
public:
    Labels() = default;
    Labels(const Labels &) = delete;
    Labels &operator=(const Labels &) = delete;
    /* n > 0: the model has n classes and the names must match */
    void load(const nlohmann::json &cfg, const char *form, uint32_t n);
    const char *const *data() const { return ptrs_.empty() ? nullptr : ptrs_.data(); }
    uint32_t size() const { return static_cast<uint32_t>(ptrs_.size()); }

private:
    std::vector<std::string> own_;
    std::vector<const char *> ptrs_;
};

}
