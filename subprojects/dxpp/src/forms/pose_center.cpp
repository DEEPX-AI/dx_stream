/* SPDX-License-Identifier: MIT */
/* Center-point pose, as in CenterNet "Objects as Points" (Zhou et al., 2019).
 * Heads (F32 NCHW, same HxW): hm[1] center logits, wh[2] box size, hps[2K] keypoint offsets
 * from the center, reg[2] center sub-cell offset, hm_hp[K] keypoint logits,
 * hp_offset[2] keypoint sub-cell offset. Sizes and offsets are in head cells.
 * Keypoints follow CenterNet multi_pose_decode: integer center + hps, snapped to the nearest
 * hm_hp peak (+ hp_offset) inside the box and within 0.3 * max(w, h); score = that peak's. */
#include <algorithm>
#include <cmath>
#include <vector>
#include "core/family.h"
#include "core/nms.h"

namespace dxpp {
namespace {

const char *const kHeads = "pose_center: need F32 NCHW hm[1], wh[2], hps[2K], reg[2], "
                           "hm_hp[K], hp_offset[2] of the same HxW";

enum { HM, WH, HPS, REG, HM_HP, OFF };

/* returns K */
uint32_t check_heads(const dxpp_tensor_view_t *t, uint32_t n)
{
    require(n == 6, "pose_center: need 6 outputs (hm, wh, hps, reg, hm_hp, hp_offset)");
    for (uint32_t i = 0; i < 6; i++)
        require(t[i].dtype == DXPP_DTYPE_F32 && t[i].rank == 4 && t[i].dims[0] == 1 &&
                    t[i].dims[2] == t[0].dims[2] && t[i].dims[3] == t[0].dims[3],
                kHeads);
    uint32_t k = t[HM_HP].dims[1];
    const uint32_t ch[6] = { 1, 2, 2 * k, 2, k, 2 };
    for (uint32_t i = 0; i < 6; i++)
        require(t[i].dims[1] == ch[i], kHeads);
    require(k > 0 && t[0].dims[2] > 0 && t[0].dims[3] > 0, kHeads);
    return k;
}

float at(const dxpp_tensor_view_t &t, uint32_t c, uint32_t y, uint32_t x)
{
    return ld_f32(static_cast<const uint8_t *>(t.data) + static_cast<size_t>(c) * t.strides[1] +
                  static_cast<size_t>(y) * t.strides[2] + static_cast<size_t>(x) * t.strides[3]);
}

float sigmoid(float v)
{
    return 1.0f / (1.0f + std::exp(-v));
}

struct Peak {
    float score;
    uint32_t idx;
};

struct Point {
    float x, y, score;
};

float logit(float p)
{
    if (p <= 0)
        return -INFINITY;
    if (p >= 1)
        return INFINITY;
    return std::log(p / (1 - p));
}

/* 3x3 local maxima of channel c with logit > thr, best first, at most top */
void find_peaks(const dxpp_tensor_view_t &t, uint32_t c, float thr, size_t top,
                std::vector<Peak> &out)
{
    const uint32_t H = t.dims[2], W = t.dims[3];
    out.clear();
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            float v = at(t, c, y, x);
            if (!(v > thr))
                continue;
            bool peak = true;
            for (uint32_t yy = y ? y - 1 : 0; yy <= std::min(y + 1, H - 1) && peak; yy++)
                for (uint32_t xx = x ? x - 1 : 0; xx <= std::min(x + 1, W - 1); xx++)
                    peak = peak && v >= at(t, c, yy, xx);
            if (peak)
                out.push_back(Peak{ sigmoid(v), y * W + x });
        }
    top = std::min(out.size(), top);
    std::partial_sort(out.begin(), out.begin() + top, out.end(), [](const Peak &a, const Peak &b) {
        return a.score != b.score ? a.score > b.score : a.idx < b.idx;
    });
    out.resize(top);
}

class PoseCenter : public Family {
public:
    PoseCenter(const dxpp_model_view_t &mi, const nlohmann::json &cfg)
    {
        cfg_check(cfg, "pose_center", { "score_threshold", "nms_threshold", "top_k" });
        check_heads(mi.outputs, mi.n_outputs);
        score_thr_ = cfg_float(cfg, "score_threshold", 0.3f);
        nms_thr_ = cfg_float(cfg, "nms_threshold", 0.5f);
        top_k_ = cfg_int(cfg, "top_k", 100);
        require(top_k_ > 0, "pose_center: top_k must be positive");
        w_ = static_cast<float>(mi.in_w);
        h_ = static_cast<float>(mi.in_h);
    }

protected:
    void process(const dxpp_tensor_view_t *t, uint32_t n) override
    {
        const uint32_t k = check_heads(t, n), H = t[HM].dims[2], W = t[HM].dims[3];
        find_peaks(t[HM], 0, logit(score_thr_), static_cast<size_t>(top_k_), peaks_);
        joint_peaks(t, k, W);
        const float sx = w_ / W, sy = h_ / H;
        dets_.clear();
        kpts_.resize(peaks_.size() * k);
        for (size_t i = 0; i < peaks_.size(); i++) {
            const uint32_t y = peaks_[i].idx / W, x = peaks_[i].idx % W;
            const float cx = x + at(t[REG], 0, y, x), cy = y + at(t[REG], 1, y, x);
            const float bw = at(t[WH], 0, y, x), bh = at(t[WH], 1, y, x);
            const float l = cx - bw / 2, r = cx + bw / 2, tp = cy - bh / 2, b = cy + bh / 2;
            const float lim = 0.3f * std::max(bw, bh);
            dxpp_rect_t box = { clampf(l * sx, w_), clampf(tp * sy, h_), clampf(r * sx, w_),
                                clampf(b * sy, h_) };
            for (uint32_t j = 0; j < k; j++) {
                float kx = x + at(t[HPS], 2 * j, y, x), ky = y + at(t[HPS], 2 * j + 1, y, x);
                const Point *near = nullptr;
                float best = INFINITY;
                for (size_t p = jstart_[j]; p < jstart_[j + 1]; p++) {
                    float d = std::hypot(jp_[p].x - kx, jp_[p].y - ky);
                    if (d < best) {
                        best = d;
                        near = &jp_[p];
                    }
                }
                if (near && near->x >= l && near->x <= r && near->y >= tp && near->y <= b &&
                    best <= lim) {
                    kx = near->x;
                    ky = near->y;
                }
                kpts_[i * k + j] = dxpp_point_t{ clampf(kx * sx, w_), clampf(ky * sy, h_), 0,
                                                 near ? near->score : 0.0f };
            }
            dets_.push_back(Det{ box, peaks_[i].score, 0, static_cast<uint32_t>(i) });
        }
        for (const Det &d : nms(dets_, nms_thr_))
            add_object(d.box, d.score, 0, &kpts_[static_cast<size_t>(d.aux) * k], k);
    }

private:
    static float clampf(float v, float hi) { return std::min(std::max(v, 0.0f), hi); }

    /* hm_hp peaks above .1 per joint, positions in cells + hp_offset at the peak */
    void joint_peaks(const dxpp_tensor_view_t *t, uint32_t k, uint32_t W)
    {
        static const float thr = logit(0.1f);
        jp_.clear();
        jstart_.assign(1, 0);
        for (uint32_t j = 0; j < k; j++) {
            find_peaks(t[HM_HP], j, thr, static_cast<size_t>(top_k_), cand_);
            for (const Peak &p : cand_) {
                const uint32_t y = p.idx / W, x = p.idx % W;
                jp_.push_back(Point{ x + at(t[OFF], 0, y, x), y + at(t[OFF], 1, y, x), p.score });
            }
            jstart_.push_back(jp_.size());
        }
    }

    float score_thr_, nms_thr_, w_, h_;
    int top_k_;
    std::vector<Peak> peaks_, cand_;
    std::vector<Point> jp_;
    std::vector<size_t> jstart_;
    std::vector<Det> dets_;
    std::vector<dxpp_point_t> kpts_;
};

}
}

DXPP_EXPORT const dxpp_postproc_t *dxpp_postproc_entry(void)
{
    return dxpp::plugin_of<dxpp::PoseCenter>();
}
