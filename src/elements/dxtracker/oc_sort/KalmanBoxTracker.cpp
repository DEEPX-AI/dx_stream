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

#include <algorithm>
#include "KalmanBoxTracker.hpp"
#include <utility>
namespace ocsort {
KalmanBoxTracker::KalmanBoxTracker(Eigen::VectorXf bbox_, int cls_, int idx_,
                                   uint64_t id_count_, int delta_t_) 
    : bbox(std::move(bbox_)),
      id(id_count_),
      conf(bbox(4)),
      cls(cls_),
      idx(idx_),
      delta_t(delta_t_) {
    Eigen::Matrix<float, 7, 7> F_temp;
    F_temp << 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0,
        0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0,
        0, 0, 1;
    kf->set_F(F_temp);

    Eigen::Matrix<float, 4, 7> H_temp;
    H_temp << 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0,
        0, 0, 1, 0, 0, 0;
    kf->set_H(H_temp);
    Eigen::Matrix<float, 4, 4> R_temp = kf->get_R();
    R_temp.block(2, 2, 2, 2) *= 10.0;
    kf->set_R(R_temp);

    Eigen::MatrixXf P_temp = kf->get_P();
    P_temp.block(4, 4, 3, 3) *= 1000.0;
    P_temp *= 10.0;
    kf->set_P(P_temp);

    Eigen::MatrixXf Q_temp = kf->get_Q();
    Q_temp.bottomRightCorner(1, 1)(0, 0) *= 0.01f;
    Q_temp.block(4, 4, 3, 3) *= 0.01f;
    kf->set_Q(Q_temp);

    Eigen::VectorXf x_temp = kf->get_x();
    x_temp.head<4>() = convert_bbox_to_z(bbox);
    kf->set_x(x_temp);
}

void KalmanBoxTracker::update(Eigen::VectorXf *bbox_, int cls_, int idx_) {
    if (bbox_ == nullptr) {
        Eigen::VectorXf tmp;
        kf->update(tmp);
        return;
    }

    conf = (*bbox_)[4];
    cls = cls_;
    idx = idx_;

    if (int(last_observation.sum()) >= 0) {
        const Eigen::VectorXf *prev = oldest_obs_in_window(observations, age, delta_t);
        Eigen::VectorXf previous_box_tmp = last_observation.transpose();
        if (prev)
            previous_box_tmp = *prev;

        velocity = speed_direction(previous_box_tmp, *bbox_);
    }

    last_observation = *bbox_;
    observations[age] = *bbox_;

    // Drop observations that can no longer be read.
    //
    // Only three places read `observations`, and all three look at the last
    // delta_t entries:
    //   1. oldest_obs_in_window() just above        (ages age-delta_t..age-1)
    //   2. k_previous_obs(): oldest_obs_in_window() (ages cur_age-delta_t..cur_age-1)
    //   3. k_previous_obs() fallback max_element — the entry just inserted is
    //      the largest key
    // `age` only increases, so keys older than `age - delta_t` are never read
    // again. Upstream keeps them because a 30-60 second MOT clip does not care.
    // A 24/7 pipeline does: one track adds one entry per frame forever, which is
    // 864,000 entries a day at 10 fps.
    //
    // How many to keep comes from delta_t. A hardcoded number would go quietly
    // wrong the moment the setting changes. A negative delta_t is clamped to 0
    // here; otherwise this would erase the entry just inserted and leave the
    // fallback scanning an empty map.
    const int keep_from = age - std::max(0, delta_t);
    for (; oldest_obs_age < keep_from; ++oldest_obs_age)
        observations.erase(oldest_obs_age);
    time_since_update = 0;
    history.clear();
    hits += 1;
    hit_streak += 1;

    Eigen::VectorXf tmp = convert_bbox_to_z(*bbox_);
    kf->update(tmp);
}

void KalmanBoxTracker::advance() {
    Eigen::VectorXf x_temp = kf->get_x();
    if (x_temp(6) + x_temp(2) <= 0)
        x_temp(6) *= 0.0f;
    kf->set_x(x_temp);
    kf->predict();
    age += 1;
}

Eigen::VectorXf KalmanBoxTracker::predict_only() {
    advance();
    return get_state();
}

Eigen::RowVectorXf KalmanBoxTracker::predict() {
    advance();
    if (time_since_update > 0)
        hit_streak = 0;
    time_since_update += 1;
    history.push_back(convert_x_to_bbox(kf->get_x()));
    return convert_x_to_bbox(kf->get_x());
}
Eigen::VectorXf KalmanBoxTracker::get_state() const {
    return convert_x_to_bbox(kf->get_x());
}
} // namespace ocsort