/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 *
 * This file uses OC_SORT (MIT License) - Copyright (c) 2021 Yifu Zhang.
 * This file uses OC_SORT_CPP (MIT License) - Copyright (c) 2023 Yueqi Guo.
 */

#ifndef OC_SORT_CPP_ASSOCIATION_HPP
#define OC_SORT_CPP_ASSOCIATION_HPP

#include "lapjv.hpp"
#include "vector"
#include <algorithm>
#include <eigen3/Eigen/Dense>

namespace ocsort {
std::tuple<Eigen::MatrixXf, Eigen::MatrixXf>
speed_direction_batch(const Eigen::MatrixXf &dets,
                      const Eigen::MatrixXf &tracks);
Eigen::MatrixXf iou_batch(const Eigen::MatrixXf &bboxes1,
                          const Eigen::MatrixXf &bboxes2);
Eigen::MatrixXf giou_batch(const Eigen::MatrixXf &bboxes1,
                           const Eigen::MatrixXf &bboxes2);
std::tuple<std::vector<Eigen::Matrix<int, 1, 2>>, std::vector<int>,
           std::vector<int>>
associate(Eigen::MatrixXf detections, Eigen::MatrixXf trackers,
          float iou_threshold, Eigen::MatrixXf velocities,
          Eigen::MatrixXf previous_obs_, float vdc_weight);

const double PI = 3.1415926;
} // namespace ocsort

#endif // OC_SORT_CPP_ASSOCIATION_HPP