/* SPDX-License-Identifier: MIT */
#pragma once
#include <exception>
#include <initializer_list>
#include <memory>
#include <new>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include <dxpp/dxpp_postproc.h>
#include "core/tensor.h"

namespace dxpp {

class Family {
public:
    virtual ~Family() = default;
    const dxpp_result_view_t *run(const dxpp_tensor_view_t *in, uint32_t n);

protected:
    virtual void process(const dxpp_tensor_view_t *in, uint32_t n) = 0;
    size_t add_object(const dxpp_rect_t &box, float score, int32_t label,
                      const dxpp_point_t *kpts = nullptr, uint32_t n_kpts = 0);
    void set_obb(size_t obj, float cx, float cy, float w, float h, float angle);
    uint8_t *add_object_mask(size_t obj, uint32_t w, uint32_t h);
    void add_cls(int32_t label, float score);
    uint8_t *add_seg_map(uint32_t w, uint32_t h);
    float *add_depth_map(uint32_t w, uint32_t h);
    void set_labels(const char *const *labels, uint32_t n);

private:
    dxpp_result_view_t res_{};
    std::vector<dxpp_object_view_t> objs_;
    std::vector<dxpp_point_t> pts_;
    std::vector<size_t> kpt_off_;
    std::vector<float> obb_;
    std::vector<long> obb_off_;
    std::vector<dxpp_map_view_t> masks_;
    std::vector<std::vector<uint8_t>> mask_data_;
    std::vector<long> mask_idx_;
    std::vector<int32_t> cls_label_;
    std::vector<float> cls_score_;
    std::vector<dxpp_map_view_t> maps_;
    std::vector<std::vector<uint8_t>> map_data_;
    void *add_map(uint32_t kind, uint32_t w, uint32_t h, uint32_t elem);
    const char *const *labels_ = nullptr;
    uint32_t n_labels_ = 0;
};

float cfg_float(const nlohmann::json &cfg, const char *key, float def);
int cfg_int(const nlohmann::json &cfg, const char *key, int def);
/* throws "<form>: unknown param '<k>'" for a key not in keys */
void cfg_check(const nlohmann::json &cfg, const char *form,
               std::initializer_list<const char *> keys);

namespace detail {

struct Ctx {
    std::unique_ptr<Family> f;
    std::string err;
};

void set_error(Ctx *c, const std::exception &e) noexcept;
int do_process(void *c, const dxpp_tensor_view_t *in, uint32_t n,
               const dxpp_result_view_t **out) noexcept;
void do_destroy(void *c) noexcept;
const char *do_last_error(void *c) noexcept;

/* on failure *out still holds a ctx whose last_error says why */
template <class F>
int do_create(const dxpp_model_view_t *mi, const char *cfg, void **out) noexcept
{
    if (!out)
        return -1;
    Ctx *c = new (std::nothrow) Ctx;
    *out = c;
    if (!c)
        return -1;
    try {
        require(mi && mi->struct_size >= sizeof *mi, "bad model info");
        nlohmann::json j = nlohmann::json::parse(cfg && *cfg ? cfg : "{}");
        require(j.is_object(), "config must be a JSON object");
        c->f.reset(new F(*mi, j));
        return 0;
    } catch (const std::exception &e) {
        set_error(c, e);
        return -1;
    }
}

}

template <class F>
const dxpp_postproc_t *plugin_of()
{
    static const dxpp_postproc_t p = { sizeof(dxpp_postproc_t), detail::do_create<F>,
                                      detail::do_process, detail::do_destroy,
                                      detail::do_last_error };
    return &p;
}

}
