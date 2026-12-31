/* SPDX-License-Identifier: MIT */
/* Per-row detections, as in SSD (Liu et al., 2016) with box decoding inside the model:
 * scores [1,N,C] (column 0 is background) and corner boxes [1,N,4] in [0,1], in either
 * output order. Each class above score_threshold goes through its own NMS. */
#include <algorithm>
#include <vector>
#include "core/family.h"
#include "core/labels.h"
#include "core/nms.h"

namespace dxpp {
namespace {

const char *const kShape = "det_rows: need two outputs, scores [1,N,C] and boxes [1,N,4]";

uint32_t last_dim(const dxpp_tensor_view_t &t)
{
    return t.dims[t.rank - 1];
}

/* index of the boxes output; throws unless the outputs are scores and boxes */
uint32_t boxes_index(const dxpp_tensor_view_t *t, uint32_t n)
{
    require(n == 2, kShape);
    for (uint32_t i = 0; i < 2; i++)
        require(t[i].dtype == DXPP_DTYPE_F32 && leading_ones(t[i], 2), kShape);
    require((last_dim(t[0]) == 4) != (last_dim(t[1]) == 4),
            "det_rows: exactly one output must be boxes [1,N,4]");
    uint32_t b = last_dim(t[0]) == 4 ? 0 : 1;
    const dxpp_tensor_view_t &s = t[1 - b];
    require(last_dim(s) >= 2, "det_rows: scores need a background column and at least one class");
    require(s.dims[s.rank - 2] == t[b].dims[t[b].rank - 2],
            "det_rows: scores and boxes have different N");
    return b;
}

float clamp01(float v)
{
    return std::min(std::max(v, 0.0f), 1.0f);
}

class DetRows : public Family {
public:
    DetRows(const dxpp_model_view_t &mi, const nlohmann::json &cfg)
    {
        cfg_check(cfg, "det_rows", { "score_threshold", "nms_threshold", "max_det", "labels" });
        uint32_t b = boxes_index(mi.outputs, mi.n_outputs);
        score_thr_ = cfg_float(cfg, "score_threshold", 0.3f);
        nms_thr_ = cfg_float(cfg, "nms_threshold", 0.45f);
        max_det_ = cfg_int(cfg, "max_det", 100);
        require(max_det_ > 0, "det_rows: max_det must be positive");
        w_ = static_cast<float>(mi.in_w);
        h_ = static_cast<float>(mi.in_h);
        labels_.load(cfg, "det_rows", last_dim(mi.outputs[1 - b]) - 1);
        set_labels(labels_.data(), labels_.size());
    }

protected:
    void process(const dxpp_tensor_view_t *in, uint32_t n) override
    {
        uint32_t b = boxes_index(in, n);
        Rows box = rows_of(in[b]), sc = rows_of(in[1 - b]);
        per_class_.resize(sc.c - 1);
        for (std::vector<Det> &v : per_class_)
            v.clear();
        for (uint32_t i = 0; i < sc.n; i++)
            for (uint32_t j = 1; j < sc.c; j++) {
                float s = sc.f(i, j);
                if (s <= score_thr_)
                    continue;
                dxpp_rect_t r = { clamp01(box.f(i, 0)) * w_, clamp01(box.f(i, 1)) * h_,
                                  clamp01(box.f(i, 2)) * w_, clamp01(box.f(i, 3)) * h_ };
                per_class_[j - 1].push_back(Det{ r, s, static_cast<int32_t>(j - 1), i });
            }
        dets_.clear();
        for (const std::vector<Det> &v : per_class_) {
            std::vector<Det> k = nms(v, nms_thr_);
            dets_.insert(dets_.end(), k.begin(), k.end());
        }
        std::stable_sort(dets_.begin(), dets_.end(),
                         [](const Det &a, const Det &b) { return a.score > b.score; });
        if (dets_.size() > static_cast<size_t>(max_det_))
            dets_.resize(max_det_);
        for (const Det &d : dets_)
            add_object(d.box, d.score, d.label);
    }

private:
    float score_thr_, nms_thr_, w_, h_;
    int max_det_;
    Labels labels_;
    std::vector<std::vector<Det>> per_class_;
    std::vector<Det> dets_;
};

}
}

DXPP_EXPORT const dxpp_postproc_t *dxpp_postproc_entry(void)
{
    return dxpp::plugin_of<dxpp::DetRows>();
}
