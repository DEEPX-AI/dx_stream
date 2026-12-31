/* SPDX-License-Identifier: MIT */
/* Class scores [1,C] -> the top_k classes. Scores that are not already a probability
 * distribution go through softmax. A single value is taken as the class id. */
#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>
#include "core/family.h"
#include "core/labels.h"

namespace dxpp {
namespace {

const char *const kShape = "cls_topk: need one F32 output [1,C]";

bool is_scores(const dxpp_tensor_view_t &t)
{
    return t.dtype == DXPP_DTYPE_F32 && leading_ones(t, 1);
}

/* quantized softmax outputs sum to 1 only within ~0.5% */
bool is_distribution(const std::vector<float> &v)
{
    double sum = 0;
    for (float x : v) {
        if (x < -1e-4f || x > 1.0f + 1e-4f)
            return false;
        sum += x;
    }
    return std::fabs(sum - 1.0) <= 1e-2;
}

void softmax(std::vector<float> &v)
{
    float mx = *std::max_element(v.begin(), v.end());
    float sum = 0;
    for (float &x : v) {
        x = std::exp(x - mx);
        sum += x;
    }
    for (float &x : v)
        x /= sum;
}

class ClsTopk : public Family {
public:
    ClsTopk(const dxpp_model_view_t &mi, const nlohmann::json &cfg)
    {
        cfg_check(cfg, "cls_topk", { "top_k", "labels" });
        require(mi.n_outputs == 1 && is_scores(mi.outputs[0]), kShape);
        top_k_ = cfg_int(cfg, "top_k", 5);
        require(top_k_ > 0, "cls_topk: top_k must be positive");
        uint32_t c = mi.outputs[0].dims[mi.outputs[0].rank - 1];
        labels_.load(cfg, "cls_topk", c > 1 ? c : 0);
        set_labels(labels_.data(), labels_.size());
    }

protected:
    void process(const dxpp_tensor_view_t *in, uint32_t n) override
    {
        require(n == 1 && is_scores(in[0]), kShape);
        size_t c = num_elements(in[0]);
        if (c == 1) {
            add_cls(static_cast<int32_t>(f32(in[0], 0)), 1.0f);
            return;
        }
        p_.resize(c);
        for (size_t i = 0; i < c; i++)
            p_[i] = f32(in[0], i);
        if (!is_distribution(p_))
            softmax(p_);
        idx_.resize(c);
        std::iota(idx_.begin(), idx_.end(), 0);
        size_t k = std::min(static_cast<size_t>(top_k_), c);
        std::partial_sort(idx_.begin(), idx_.begin() + k, idx_.end(), [this](size_t a, size_t b) {
            return p_[a] != p_[b] ? p_[a] > p_[b] : a < b;
        });
        for (size_t i = 0; i < k; i++)
            add_cls(static_cast<int32_t>(idx_[i]), p_[idx_[i]]);
    }

private:
    int top_k_;
    Labels labels_;
    std::vector<float> p_;
    std::vector<size_t> idx_;
};

}
}

DXPP_EXPORT const dxpp_postproc_t *dxpp_postproc_entry(void)
{
    return dxpp::plugin_of<dxpp::ClsTopk>();
}
