/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 *
 * Derived from OC_SORT (https://github.com/noahcao/OC_SORT, MIT License,
 * Copyright (c) 2021 Yifu Zhang) and OC_SORT_CPP (https://github.com/Postroggy/OC_SORT_CPP,
 * MIT License, Copyright (c) 2023 Yueqi Guo). The upstream parts stay under the MIT License
 * (full text in THIRD_PARTY_NOTICES); the DEEPX notice above covers DEEPX's modifications.
 */

#ifndef OC_SORT_CPP_OCSORT_HPP
#define OC_SORT_CPP_OCSORT_HPP
#include "Association.hpp"
#include "KalmanBoxTracker.hpp"
#include "lapjv.hpp"
#include <functional>
#include <unordered_map>

namespace ocsort {

struct Params {
    float det_thresh = 0.5f;
    int max_age = 30;
    int min_hits = 3;
    float iou_threshold = 0.3f;
    int delta_t = 3;
    bool use_giou = false; // asso_func: "giou" or "iou"
    float inertia = 0.2f;
    bool use_byte = false;
    unsigned max_predict_frames = 30; // dxtracker only: predict-only frames a track is attached
};

struct Track {
    Eigen::Vector4f box; // x1, y1, x2, y2
    uint64_t id;         // >= 1
    int cls;
    float score;
    int index;           // input index of the matched detection, -1 from predict_only()
};

class OCSort {
  public:
    explicit OCSort(const Params &params);
    // dets rows: x1, y1, x2, y2, score, class, input index.
    std::vector<Track> update(const Eigen::MatrixXf &dets);
    // Frame without detections run: advances every track one frame without aging it and
    // returns the predicted boxes of all tracks.
    std::vector<Track> predict_only();
    // why an assignment of the last update failed (those pairs stayed unmatched), empty: none
    const std::string &match_error() const { return match_error_; }

    uint64_t id_count;
    float det_thresh;
    int max_age;
    int min_hits;
    float iou_threshold;
    int delta_t;
    std::function<Eigen::MatrixXf(const Eigen::MatrixXf &,
                                  const Eigen::MatrixXf &)>
        asso_func;
    float inertia;
    bool use_byte;
    std::vector<std::unique_ptr<KalmanBoxTracker>> trackers;
    int frame_count;

  private:
    mutable std::string match_error_;

    void SplitDetections(const Eigen::MatrixXf &input_dets_raw,
                         Eigen::MatrixXf &high_conf_dets,
                         Eigen::MatrixXf &low_conf_dets) const;

    void PrepareTrackDataForAssociation(
        Eigen::MatrixXf &out_predicted_bbox_states,
        Eigen::MatrixXf &out_velocities,
        Eigen::MatrixXf &out_last_observed_bboxes,
        Eigen::MatrixXf &out_k_previous_observations_matrix);

    void PerformFirstPassAssociation(
        const Eigen::MatrixXf &high_conf_dets,
        const Eigen::MatrixXf &predicted_track_bboxes,
        const Eigen::MatrixXf &velocities,
        const Eigen::MatrixXf &k_observations_data,
        std::vector<Eigen::Matrix<int, 1, 2>> &out_matched_pairs,
        std::vector<int> &out_unmatched_det_indices,
        std::vector<int> &out_unmatched_trk_indices) const;

    void UpdateTrackersFromMatches(
        const std::vector<Eigen::Matrix<int, 1, 2>> &matched_pairs,
        const Eigen::MatrixXf &source_dets_matrix,
        const std::vector<int> *det_indices_map = nullptr);

    std::vector<Eigen::Matrix<int, 1, 2>>
    SolveHungarianAssignment(const Eigen::MatrixXf &iou_matrix,
                             float cost_threshold_for_lapjv) const;

    Eigen::MatrixXf BuildSubMatrix(const Eigen::MatrixXf &source_matrix,
                                   const std::vector<int> &row_indices) const;

    void
    PerformByteAssociation(const Eigen::MatrixXf &low_conf_dets,
                           const Eigen::MatrixXf &all_predicted_track_bboxes,
                           std::vector<int> &unmatched_trk_indices);

    void
    PerformIOUReAssociation(const Eigen::MatrixXf &high_conf_dets,
                            const Eigen::MatrixXf &all_last_observed_bboxes,
                            std::vector<int> &unmatched_det_indices,
                            std::vector<int> &unmatched_trk_indices);

    void ManageUnmatchedAndCreateNewTrackers(
        const Eigen::MatrixXf &high_conf_dets,
        const std::vector<int> &final_unmatched_det_indices,
        const std::vector<int> &final_unmatched_trk_indices);

    std::vector<Track> GenerateOutputAndCleanup();
};

} // namespace ocsort
#endif // OC_SORT_CPP_OCSORT_HPP