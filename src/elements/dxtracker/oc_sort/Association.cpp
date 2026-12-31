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

#include "Association.hpp"
#include <iomanip>
#include <iostream>

namespace ocsort {
std::tuple<Eigen::MatrixXf, Eigen::MatrixXf>
speed_direction_batch(const Eigen::MatrixXf &dets,
                      const Eigen::MatrixXf &tracks) {
    Eigen::VectorXf CX1 = (dets.col(0) + dets.col(2)) / 2.0;
    Eigen::VectorXf CY1 = (dets.col(1) + dets.col(3)) / 2.f;
    Eigen::MatrixXf CX2 = (tracks.col(0) + tracks.col(2)) / 2.f;
    Eigen::MatrixXf CY2 = (tracks.col(1) + tracks.col(3)) / 2.f;
    Eigen::MatrixXf dx = CX1.transpose().replicate(tracks.rows(), 1) -
                         CX2.replicate(1, dets.rows());
    Eigen::MatrixXf dy = CY1.transpose().replicate(tracks.rows(), 1) -
                         CY2.replicate(1, dets.rows());
    Eigen::MatrixXf norm =
        (dx.array().square() + dy.array().square()).sqrt() + 1e-6f;
    dx = dx.array() / norm.array();
    dy = dy.array() / norm.array();
    return std::make_tuple(dy, dx);
}
Eigen::MatrixXf iou_batch(const Eigen::MatrixXf &bboxes1,
                          const Eigen::MatrixXf &bboxes2) {
    Eigen::Matrix<float, Eigen::Dynamic, 1> a =
        bboxes1.col(0); // bboxes1[..., 0] (n1,1)
    Eigen::Matrix<float, 1, Eigen::Dynamic> b =
        bboxes2.col(0); // bboxes2[..., 0] (1,n2)
    Eigen::MatrixXf xx1 =
        (a.replicate(1, b.cols())).cwiseMax(b.replicate(a.rows(), 1));
    a = bboxes1.col(1); // bboxes1[..., 1]
    b = bboxes2.col(1); // bboxes2[..., 1]
    Eigen::MatrixXf yy1 =
        (a.replicate(1, b.cols())).cwiseMax(b.replicate(a.rows(), 1));
    a = bboxes1.col(2); // bboxes1[..., 2]
    b = bboxes2.col(2); // bboxes1[..., 2]
    Eigen::MatrixXf xx2 =
        (a.replicate(1, b.cols())).cwiseMin(b.replicate(a.rows(), 1));
    a = bboxes1.col(3); // bboxes1[..., 3]
    b = bboxes2.col(3); // bboxes1[..., 3]
    Eigen::MatrixXf yy2 =
        (a.replicate(1, b.cols())).cwiseMin(b.replicate(a.rows(), 1));
    Eigen::MatrixXf w = (xx2 - xx1).cwiseMax(0);
    Eigen::MatrixXf h = (yy2 - yy1).cwiseMax(0);
    Eigen::MatrixXf wh = w.array() * h.array();
    a = (bboxes1.col(2) - bboxes1.col(0)).array() *
        (bboxes1.col(3) - bboxes1.col(1)).array();
    b = (bboxes2.col(2) - bboxes2.col(0)).array() *
        (bboxes2.col(3) - bboxes2.col(1)).array();
    Eigen::MatrixXf part1_ = a.replicate(1, b.cols());
    Eigen::MatrixXf part2_ = b.replicate(a.rows(), 1);
    Eigen::MatrixXf Sum = part1_ + part2_ - wh;
    // No union (boxes without area): no overlap rather than 0/0.
    return (Sum.array() > 0).select(wh.array() / Sum.array(), 0.0f).matrix();
}

Eigen::MatrixXf giou_batch(const Eigen::MatrixXf &bboxes1,
                           const Eigen::MatrixXf &bboxes2) {
    Eigen::Matrix<float, Eigen::Dynamic, 1> a =
        bboxes1.col(0); // bboxes1[..., 0] (n1,1)
    Eigen::Matrix<float, 1, Eigen::Dynamic> b =
        bboxes2.col(0); // bboxes2[..., 0] (1,n2)
    Eigen::MatrixXf xx1 =
        (a.replicate(1, b.cols())).cwiseMax(b.replicate(a.rows(), 1));
    a = bboxes1.col(1); // bboxes1[..., 1]
    b = bboxes2.col(1); // bboxes2[..., 1]
    Eigen::MatrixXf yy1 =
        (a.replicate(1, b.cols())).cwiseMax(b.replicate(a.rows(), 1));
    a = bboxes1.col(2); // bboxes1[..., 2]
    b = bboxes2.col(2); // bboxes1[..., 2]
    Eigen::MatrixXf xx2 =
        (a.replicate(1, b.cols())).cwiseMin(b.replicate(a.rows(), 1));
    a = bboxes1.col(3); // bboxes1[..., 3]
    b = bboxes2.col(3); // bboxes1[..., 3]
    Eigen::MatrixXf yy2 =
        (a.replicate(1, b.cols())).cwiseMin(b.replicate(a.rows(), 1));
    Eigen::MatrixXf w = (xx2 - xx1).cwiseMax(0);
    Eigen::MatrixXf h = (yy2 - yy1).cwiseMax(0);
    Eigen::MatrixXf wh = w.array() * h.array();
    a = (bboxes1.col(2) - bboxes1.col(0)).array() *
        (bboxes1.col(3) - bboxes1.col(1)).array();
    b = (bboxes2.col(2) - bboxes2.col(0)).array() *
        (bboxes2.col(3) - bboxes2.col(1)).array();
    Eigen::MatrixXf part1_ = a.replicate(1, b.cols());
    Eigen::MatrixXf part2_ = b.replicate(a.rows(), 1);
    Eigen::MatrixXf Sum = part1_ + part2_ - wh;
    Eigen::MatrixXf iou = (Sum.array() > 0).select(wh.array() / Sum.array(), 0.0f).matrix();

    a = bboxes1.col(0);
    b = bboxes2.col(0);
    Eigen::MatrixXf xxc1 =
        (a.replicate(1, b.cols())).cwiseMin(b.replicate(a.rows(), 1));
    a = bboxes1.col(1); // bboxes1[..., 1]
    b = bboxes2.col(1); // bboxes2[..., 1]
    Eigen::MatrixXf yyc1 =
        (a.replicate(1, b.cols())).cwiseMin(b.replicate(a.rows(), 1));
    a = bboxes1.col(2); // bboxes1[..., 2]
    b = bboxes2.col(2); // bboxes1[..., 2]
    Eigen::MatrixXf xxc2 =
        (a.replicate(1, b.cols())).cwiseMax(b.replicate(a.rows(), 1));
    a = bboxes1.col(3); // bboxes1[..., 3]
    b = bboxes2.col(3); // bboxes1[..., 3]
    Eigen::MatrixXf yyc2 =
        (a.replicate(1, b.cols())).cwiseMax(b.replicate(a.rows(), 1));

    Eigen::MatrixXf wc = xxc2 - xxc1;
    Eigen::MatrixXf hc = yyc2 - yyc1;

    // Upstream has `assert((wc > 0).all() and (hc > 0).all())` here
    // (association.py). That is a precondition check, not a branch. The port
    // turned it into an inverted if, so the normal path — where the condition
    // holds — returned plain IoU instead of GIoU. For valid boxes xxc2 > xxc1 is
    // always true, so this function was an IoU function despite its name.
    // Degenerate boxes would divide by zero, so fall back to IoU rather than
    // assert: aborting is not an option inside a GStreamer pipeline.
    if (!((wc.array() > 0).all() && (hc.array() > 0).all()))
        return iou;

    Eigen::MatrixXf area_enclose = wc.array() * hc.array();
    // Subtract the union (`Sum` above). The port subtracted the intersection.
    Eigen::MatrixXf giou =
        iou.array() - (area_enclose.array() - Sum.array()) / area_enclose.array();
    giou = (giou.array() + 1) / 2.0;
    return (Sum.array() > 0).select(giou.array(), 0.0f).matrix();
}

void collectSimpleMatches(
    const Eigen::MatrixXf &a,
    Eigen::Matrix<float, Eigen::Dynamic, 2> &matched_indices) {
    for (int i = 0; i < a.rows(); ++i) {
        for (int j = 0; j < a.cols(); ++j) {
            if (a(i, j) > 0) {
                Eigen::RowVectorXf row(2);
                row << static_cast<float>(i), static_cast<float>(j);
                matched_indices.conservativeResize(matched_indices.rows() + 1,
                                                   Eigen::NoChange);
                matched_indices.row(matched_indices.rows() - 1) = row;
            }
        }
    }
}

void fillCostIouMatrix(const Eigen::MatrixXf &cost_matrix,
                       std::vector<std::vector<float>> &cost_iou_matrix) {
    for (int i = 0; i < cost_matrix.rows(); ++i) {
        for (int j = 0; j < cost_matrix.cols(); ++j) {
            cost_iou_matrix[i][j] = -cost_matrix(i, j);
        }
    }
}

void collectHungarianMatches(
    const std::vector<int> &rowsol, Eigen::Matrix<float, Eigen::Dynamic, 2> &matched_indices) {
    for (size_t i = 0; i < rowsol.size(); ++i) {
        if (rowsol[i] >= 0) {
            Eigen::RowVectorXf row(2);
            row << static_cast<float>(i), static_cast<float>(rowsol[i]);
            matched_indices.conservativeResize(matched_indices.rows() + 1, Eigen::NoChange);
            matched_indices.row(matched_indices.rows() - 1) = row;
        }
    }
}

std::tuple<std::vector<Eigen::Matrix<int, 1, 2>>, std::vector<int>,
           std::vector<int>>
associate(Eigen::MatrixXf detections, Eigen::MatrixXf trackers,
          float iou_threshold, Eigen::MatrixXf velocities,
          Eigen::MatrixXf previous_obs_, float vdc_weight, std::string *error) {

    if (trackers.rows() == 0) {
        std::vector<int> unmatched_dets(detections.rows());
        for (int i = 0; i < detections.rows(); ++i) {
            unmatched_dets[i] = i;
        }
        return std::make_tuple(std::vector<Eigen::Matrix<int, 1, 2>>(),
                               unmatched_dets, std::vector<int>());
    }

    Eigen::MatrixXf Y;
    Eigen::MatrixXf X;
    std::tie(Y, X) = speed_direction_batch(detections, previous_obs_);

    Eigen::MatrixXf inertia_Y = velocities.col(0);
    Eigen::MatrixXf inertia_X = velocities.col(1);
    Eigen::MatrixXf inertia_Y_ = inertia_Y.replicate(1, Y.cols());
    Eigen::MatrixXf inertia_X_ = inertia_X.replicate(1, X.cols());

    Eigen::MatrixXf diff_angle_cos =
        inertia_X_.array() * X.array() + inertia_Y_.array() * Y.array();
    diff_angle_cos = diff_angle_cos.array().min(1).max(-1).matrix();

    Eigen::MatrixXf diff_angle = Eigen::acos(diff_angle_cos.array());
    diff_angle = ((PI / 2.0f - diff_angle.array().abs()) / PI).matrix();

    Eigen::Array<bool, 1, Eigen::Dynamic> valid_mask =
        Eigen::Array<bool, Eigen::Dynamic, 1>::Ones(previous_obs_.rows());
    valid_mask *= (previous_obs_.col(4).array() >= 0).transpose();

    Eigen::MatrixXf iou_matrix = iou_batch(detections, trackers);

    // Detection confidence. Upstream reads `detections[:,-1]` from a 5-column
    // [x1,y1,x2,y2,score] array (association.py `associate`). Rows here carry two
    // extra columns so the element can map results back to the original object
    // meta — [x1,y1,x2,y2,conf,label,input_idx] — but the index was shifted by
    // one (-1 to -2) instead of two. It therefore read the label, and since
    // `angle_diff_cost = valid_mask * diff_angle * vdc_weight * scores`, a label
    // of 0 zeroed the whole term. That is `person`, so observation-centric
    // momentum has been off in every deployment since the first release commit.
    //
    // Every other access uses absolute indices (OCSort.cpp: col(4)=conf,
    // (_,5)=cls, (_,6)=input_idx). This was the only relative one, which is how
    // it drifted when columns were added. Made absolute to match.
    Eigen::MatrixXf scores =
        detections.col(4).replicate(1, trackers.rows());

    Eigen::Matrix<bool, Eigen::Dynamic, Eigen::Dynamic> valid_mask_ =
        valid_mask.transpose().replicate(1, X.cols());

    Eigen::MatrixXf angle_diff_cost =
        ((valid_mask_.cast<float>().array() * diff_angle.array()) * vdc_weight)
            .transpose()
            .array() *
        scores.array();

    Eigen::Matrix<float, Eigen::Dynamic, 2> matched_indices(0, 2);

    if (iou_matrix.rows() == 0 || iou_matrix.cols() == 0) {
        matched_indices.resize(0, 2);
    } else {
        Eigen::MatrixXf a = (iou_matrix.array() > iou_threshold).cast<float>();
        float sum1 = a.rowwise().sum().maxCoeff();
        float sum0 = a.colwise().sum().maxCoeff();

        if (std::abs(sum1 - 1) < 1e-12f && std::abs(sum0 - 1) < 1e-12f) {
            collectSimpleMatches(a, matched_indices);
        } else {
            Eigen::MatrixXf cost_matrix = iou_matrix + angle_diff_cost;
            std::vector<std::vector<float>> cost_iou_matrix(
                cost_matrix.rows(), std::vector<float>(cost_matrix.cols()));
            fillCostIouMatrix(cost_matrix, cost_iou_matrix);

            std::vector<int> rowsol;
            std::vector<int> colsol;
            execLapjv(cost_iou_matrix, rowsol, colsol, true, 0.01f, true, error);

            collectHungarianMatches(rowsol, matched_indices);
        }
    }

    std::vector<int> unmatched_detections;
    for (int i = 0; i < detections.rows(); ++i) {
        if ((matched_indices.col(0).array() == static_cast<float>(i)).sum() == 0) {
            unmatched_detections.push_back(i);
        }
    }

    std::vector<int> unmatched_trackers;
    for (int i = 0; i < trackers.rows(); ++i) {
        if ((matched_indices.col(1).array() == static_cast<float>(i)).sum() == 0) {
            unmatched_trackers.push_back(i);
        }
    }

    std::vector<Eigen::Matrix<int, 1, 2>> matches;
    for (int i = 0; i < matched_indices.rows(); ++i) {
        Eigen::Matrix<int, 1, 2> tmp = matched_indices.row(i).cast<int>();
        if (iou_matrix(tmp(0), tmp(1)) < iou_threshold) {
            unmatched_detections.push_back(tmp(0));
            unmatched_trackers.push_back(tmp(1));
        } else {
            matches.push_back(tmp);
        }
    }

    if (matches.empty()) {
        matches.clear();
    }

    return std::make_tuple(matches, unmatched_detections, unmatched_trackers);
}
} // namespace ocsort