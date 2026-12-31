/* SPDX-License-Identifier: MIT */
/* Prototype-mask instance segmentation, as in YOLACT (Bolya et al., 2019).
 * Outputs (F32): loc [1,N,4] box offsets to the priors, conf [1,N,C] (column 0 is
 * background), coef [1,N,P] mask coefficients, proto [1,H,W,P] prototypes.
 * Priors: levels of stride 8..128, three scales per level and aspect ratios 1, 1/2, 2. */
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#include "core/family.h"
#include "core/labels.h"
#include "core/nms.h"

namespace dxpp {
namespace {

const char *const kHeads =
    "inst_proto: need F32 loc [1,N,4], conf [1,N,C], coef [1,N,P], proto [1,H,W,P]";
const size_t kPreNms = 1000;

struct Heads {
    Rows loc, conf, coef;
    Planes proto;
};

Heads heads_of(const dxpp_tensor_view_t *t, uint32_t n)
{
    require(n == 4, kHeads);
    for (uint32_t i = 0; i < 4; i++)
        require(t[i].dtype == DXPP_DTYPE_F32 && leading_ones(t[i], i < 3 ? 2 : 3), kHeads);
    Heads h{ rows_of(t[0]), rows_of(t[1]), rows_of(t[2]), planes_of(t[3]) };
    require(h.loc.c == 4 && h.conf.n == h.loc.n && h.coef.n == h.loc.n && h.conf.c >= 2 &&
                h.coef.c == h.proto.c,
            kHeads);
    return h;
}

struct Prior {
    float cx, cy, w, h;
};

std::vector<Prior> make_priors(uint32_t in_w, uint32_t in_h)
{
    const uint32_t strides[5] = { 8, 16, 32, 64, 128 };
    const float scales[5] = { 24, 48, 96, 192, 384 };
    const float ratios[3] = { 1, 0.5f, 2 };
    std::vector<Prior> p;
    for (int l = 0; l < 5; l++) {
        const uint32_t fw = (in_w + strides[l] - 1) / strides[l];
        const uint32_t fh = (in_h + strides[l] - 1) / strides[l];
        for (uint32_t y = 0; y < fh; y++)
            for (uint32_t x = 0; x < fw; x++)
                for (int o = 0; o < 3; o++)
                    for (float ar : ratios) {
                        float s = scales[l] * std::pow(2.0f, o / 3.0f) * in_w / 550.0f;
                        p.push_back(Prior{ (x + 0.5f) / fw, (y + 0.5f) / fh,
                                           s * std::sqrt(ar) / in_w, s / std::sqrt(ar) / in_h });
                    }
    }
    return p;
}

float clamp01(float v)
{
    return std::min(std::max(v, 0.0f), 1.0f);
}

class InstProto : public Family {
public:
    InstProto(const dxpp_model_view_t &mi, const nlohmann::json &cfg)
    {
        cfg_check(cfg, "inst_proto", { "score_threshold", "nms_threshold", "max_det", "labels" });
        Heads h = heads_of(mi.outputs, mi.n_outputs);
        priors_ = make_priors(mi.in_w, mi.in_h);
        require(h.loc.n == priors_.size(),
                "inst_proto: " + std::to_string(h.loc.n) + " rows but " +
                    std::to_string(priors_.size()) + " priors for " + std::to_string(mi.in_w) +
                    "x" + std::to_string(mi.in_h));
        score_thr_ = cfg_float(cfg, "score_threshold", 0.3f);
        nms_thr_ = cfg_float(cfg, "nms_threshold", 0.5f);
        max_det_ = cfg_int(cfg, "max_det", 100);
        require(max_det_ > 0, "inst_proto: max_det must be positive");
        w_ = static_cast<float>(mi.in_w);
        h_ = static_cast<float>(mi.in_h);
        labels_.load(cfg, "inst_proto", h.conf.c - 1);
        set_labels(labels_.data(), labels_.size());
    }

protected:
    void process(const dxpp_tensor_view_t *in, uint32_t n) override
    {
        const Heads h = heads_of(in, n);
        require(h.loc.n == priors_.size(), "inst_proto: output rows do not match the priors");
        cand_.clear();
        for (uint32_t i = 0; i < h.conf.n; i++) {
            uint32_t best = 1;
            for (uint32_t j = 2; j < h.conf.c; j++)
                if (h.conf.f(i, j) > h.conf.f(i, best))
                    best = j;
            float s = h.conf.f(i, best);
            if (s > score_thr_)
                cand_.push_back(Det{ {}, s, static_cast<int32_t>(best - 1), i });
        }
        size_t top = std::min(cand_.size(), kPreNms);
        std::partial_sort(cand_.begin(), cand_.begin() + top, cand_.end(),
                          [](const Det &a, const Det &b) {
                              return a.score != b.score ? a.score > b.score : a.aux < b.aux;
                          });
        cand_.resize(top);
        per_class_.assign(h.conf.c - 1, {});
        for (Det &d : cand_) {
            const Prior &p = priors_[d.aux];
            float cx = p.cx + h.loc.f(d.aux, 0) * 0.1f * p.w;
            float cy = p.cy + h.loc.f(d.aux, 1) * 0.1f * p.h;
            float bw = p.w * std::exp(h.loc.f(d.aux, 2) * 0.2f);
            float bh = p.h * std::exp(h.loc.f(d.aux, 3) * 0.2f);
            d.box = { clamp01(cx - bw / 2) * w_, clamp01(cy - bh / 2) * h_,
                      clamp01(cx + bw / 2) * w_, clamp01(cy + bh / 2) * h_ };
            per_class_[d.label].push_back(d);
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
            add_mask(add_object(d.box, d.score, d.label), d, h);
    }

private:
    /* the mask covers the box at prototype resolution; a pixel is set where the logit > 0 */
    void add_mask(size_t obj, const Det &d, const Heads &h)
    {
        const uint32_t Hp = h.proto.a, Wp = h.proto.b;
        const float bw = d.box.x2 - d.box.x1, bh = d.box.y2 - d.box.y1;
        const uint32_t mw = static_cast<uint32_t>(std::max(1L, std::lround(bw * Wp / w_)));
        const uint32_t mh = static_cast<uint32_t>(std::max(1L, std::lround(bh * Hp / h_)));
        uint8_t *m = add_object_mask(obj, mw, mh);
        for (uint32_t my = 0; my < mh; my++) {
            const uint32_t gy = std::min(
                Hp - 1, static_cast<uint32_t>((d.box.y1 + (my + 0.5f) * bh / mh) * Hp / h_));
            for (uint32_t mx = 0; mx < mw; mx++) {
                const uint32_t gx = std::min(
                    Wp - 1, static_cast<uint32_t>((d.box.x1 + (mx + 0.5f) * bw / mw) * Wp / w_));
                float logit = 0;
                for (uint32_t c = 0; c < h.proto.c; c++)
                    logit += h.proto.f(gy, gx, c) * h.coef.f(d.aux, c);
                m[static_cast<size_t>(my) * mw + mx] = logit > 0 ? 255 : 0;
            }
        }
    }

    float score_thr_, nms_thr_, w_, h_;
    int max_det_;
    Labels labels_;
    std::vector<Prior> priors_;
    std::vector<Det> cand_, dets_;
    std::vector<std::vector<Det>> per_class_;
};

}
}

DXPP_EXPORT const dxpp_postproc_t *dxpp_postproc_entry(void)
{
    return dxpp::plugin_of<dxpp::InstProto>();
}
