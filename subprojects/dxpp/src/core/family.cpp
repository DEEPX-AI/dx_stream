/* SPDX-License-Identifier: MIT */
#include "core/family.h"

namespace dxpp {

const dxpp_result_view_t *Family::run(const dxpp_tensor_view_t *in, uint32_t n)
{
    objs_.clear();
    pts_.clear();
    kpt_off_.clear();
    obb_.clear();
    obb_off_.clear();
    masks_.clear();
    mask_data_.clear();
    mask_idx_.clear();
    cls_label_.clear();
    cls_score_.clear();
    maps_.clear();
    map_data_.clear();
    process(in, n);
    for (size_t i = 0; i < masks_.size(); i++)
        masks_[i].data = mask_data_[i].data();
    for (size_t i = 0; i < objs_.size(); i++) {
        objs_[i].kpts = objs_[i].n_kpts ? pts_.data() + kpt_off_[i] : nullptr;
        objs_[i].obb = obb_off_[i] >= 0 ? obb_.data() + obb_off_[i] : nullptr;
        objs_[i].mask = mask_idx_[i] >= 0 ? &masks_[mask_idx_[i]] : nullptr;
    }
    for (size_t i = 0; i < maps_.size(); i++)
        maps_[i].data = map_data_[i].data();
    res_ = dxpp_result_view_t{};
    res_.struct_size = sizeof res_;
    res_.n_objects = static_cast<uint32_t>(objs_.size());
    res_.objects = objs_.data();
    res_.n_cls = static_cast<uint32_t>(cls_label_.size());
    res_.cls_label = cls_label_.data();
    res_.cls_score = cls_score_.data();
    res_.n_maps = static_cast<uint32_t>(maps_.size());
    res_.maps = maps_.data();
    res_.n_labels = n_labels_;
    res_.labels = labels_;
    return &res_;
}

size_t Family::add_object(const dxpp_rect_t &box, float score, int32_t label,
                          const dxpp_point_t *kpts, uint32_t n_kpts)
{
    dxpp_object_view_t o{};
    o.struct_size = sizeof o;
    o.box = box;
    o.score = score;
    o.label = label;
    o.n_kpts = n_kpts;
    kpt_off_.push_back(pts_.size());
    pts_.insert(pts_.end(), kpts, kpts + n_kpts);
    obb_off_.push_back(-1);
    mask_idx_.push_back(-1);
    objs_.push_back(o);
    return objs_.size() - 1;
}

void Family::set_obb(size_t obj, float cx, float cy, float w, float h, float angle)
{
    obb_off_.at(obj) = static_cast<long>(obb_.size());
    obb_.insert(obb_.end(), { cx, cy, w, h, angle });
}

uint8_t *Family::add_object_mask(size_t obj, uint32_t w, uint32_t h)
{
    mask_idx_.at(obj) = static_cast<long>(masks_.size());
    mask_data_.emplace_back(static_cast<size_t>(w) * h);
    masks_.push_back(dxpp_map_view_t{ DXPP_MAP_MASK, w, h, w, nullptr });
    return mask_data_.back().data();
}

void Family::add_cls(int32_t label, float score)
{
    cls_label_.push_back(label);
    cls_score_.push_back(score);
}

void *Family::add_map(uint32_t kind, uint32_t w, uint32_t h, uint32_t elem)
{
    map_data_.emplace_back(static_cast<size_t>(w) * h * elem);
    maps_.push_back(dxpp_map_view_t{ kind, w, h, w * elem, nullptr });
    return map_data_.back().data();
}

uint8_t *Family::add_seg_map(uint32_t w, uint32_t h)
{
    return static_cast<uint8_t *>(add_map(DXPP_MAP_SEG, w, h, 1));
}

float *Family::add_depth_map(uint32_t w, uint32_t h)
{
    return static_cast<float *>(add_map(DXPP_MAP_DEPTH, w, h, sizeof(float)));
}

void Family::set_labels(const char *const *labels, uint32_t n)
{
    labels_ = labels;
    n_labels_ = n;
}

static void require_number(const nlohmann::json &cfg, const char *key)
{
    auto it = cfg.find(key);
    require(it == cfg.end() || it->is_number(),
            std::string("param '") + key + "' must be a number");
}

float cfg_float(const nlohmann::json &cfg, const char *key, float def)
{
    require_number(cfg, key);
    return cfg.value(key, def);
}

int cfg_int(const nlohmann::json &cfg, const char *key, int def)
{
    require_number(cfg, key);
    return cfg.value(key, def);
}

void cfg_check(const nlohmann::json &cfg, const char *form,
               std::initializer_list<const char *> keys)
{
    for (auto it = cfg.begin(); it != cfg.end(); ++it) {
        bool known = false;
        for (const char *k : keys)
            known = known || it.key() == k;
        require(known, std::string(form) + ": unknown param '" + it.key() + "'");
    }
}

namespace detail {

void set_error(Ctx *c, const std::exception &e) noexcept
{
    try {
        c->err = e.what();
    } catch (...) {
    }
}

int do_process(void *ctx, const dxpp_tensor_view_t *in, uint32_t n,
               const dxpp_result_view_t **out) noexcept
{
    if (!ctx || !out)
        return -1;
    *out = nullptr;
    Ctx *c = static_cast<Ctx *>(ctx);
    try {
        require(c->f != nullptr, "postprocess was not created");
        *out = c->f->run(in, n);
        return 0;
    } catch (const std::exception &e) {
        set_error(c, e);
        return -1;
    }
}

void do_destroy(void *c) noexcept
{
    delete static_cast<Ctx *>(c);
}

const char *do_last_error(void *c) noexcept
{
    return c ? static_cast<Ctx *>(c)->err.c_str() : "";
}

}

}
