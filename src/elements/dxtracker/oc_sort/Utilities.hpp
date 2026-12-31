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

#ifndef OC_SORT_CPP_UTILITIES_HPP
#define OC_SORT_CPP_UTILITIES_HPP
#include <Eigen/Dense>
#include <unordered_map>

namespace ocsort {
/**
 * Takes a bounding box in the form [x1,y1,x2,y2] and returns z in the form
[x,y,s,r] where x,y is the centre of the box and s is the scale/area and r is
the aspect ratio
 * @param bbox
 * @return z
 */
Eigen::VectorXf convert_bbox_to_z(Eigen::VectorXf bbox);
Eigen::VectorXf speed_direction(Eigen::VectorXf bbox1, Eigen::VectorXf bbox2);
Eigen::VectorXf convert_x_to_bbox(Eigen::VectorXf x);
// Oldest observation with age in [cur_age - k, cur_age), or nullptr. Scans the map, not the
// window: k (delta_t) can be up to INT_MAX while the map only holds the kept observations.
const Eigen::VectorXf *
oldest_obs_in_window(const std::unordered_map<int, Eigen::VectorXf> &observations_,
                     int cur_age, int k);
Eigen::VectorXf
k_previous_obs(const std::unordered_map<int, Eigen::VectorXf> &observations_,
               int cur_age, int k);
} // namespace ocsort
#endif // OC_SORT_CPP_UTILITIES_HPP