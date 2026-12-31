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

#ifndef OC_SORT_CPP_KALMANFILTER_HPP
#define OC_SORT_CPP_KALMANFILTER_HPP
#include <Eigen/Dense>
#include <map>
#include <vector>

namespace ocsort {
class KalmanFilterNew {
  public:
    KalmanFilterNew();
    KalmanFilterNew(int dim_x_, int dim_z_);
    void predict();
    void update(const Eigen::VectorXf &z_);
    void freeze();
    void unfreeze();
    KalmanFilterNew &operator=(const KalmanFilterNew &) = default;

    // Getters
    const Eigen::VectorXf& get_x() const { return x; }
    const Eigen::MatrixXf& get_P() const { return P; }
    const Eigen::MatrixXf& get_Q() const { return Q; }
    const Eigen::Matrix<float, 7, 7>& get_F() const { return F; }
    const Eigen::Matrix<float, 4, 7>& get_H() const { return H; }
    const Eigen::Matrix<float, 4, 4>& get_R() const { return R; }

    // Setters
    void set_F(const Eigen::Matrix<float, 7, 7>& F_) { F = F_; }
    void set_H(const Eigen::Matrix<float, 4, 7>& H_) { H = H_; }
    void set_R(const Eigen::Matrix<float, 4, 4>& R_) { R = R_; }
    void set_P(const Eigen::MatrixXf& P_) { P = P_; }
    void set_Q(const Eigen::MatrixXf& Q_) { Q = Q_; }
    void set_x(const Eigen::VectorXf& x_) { x = x_; }

  private:
    /// state: This is the Kalman state variable [7,1].
    Eigen::VectorXf x;
    // P: Covariance matrix. Initially declared as an identity matrix. Data type
    // is float. [7,7].
    Eigen::MatrixXf P;
    // Q: Process noise covariance matrix. [7,7].
    Eigen::MatrixXf Q;
    // B: Control matrix. Not used in target tracking. [n,n].
    Eigen::MatrixXf B;
    // F: Prediction matrix / state transition matrix. [7,7].
    Eigen::Matrix<float, 7, 7> F;
    // H: Observation model / matrix. [4,7].
    Eigen::Matrix<float, 4, 7> H;
    // R: Observation noise covariance matrix. [4,4].
    Eigen::Matrix<float, 4, 4> R;
    // _alpha_sq: Fading memory control, controlling the update weight. Float.
    float _alpha_sq = 1.0;
    // M: Measurement matrix, converting state vector x to measurement vector z.
    // [7,4]. It has the opposite effect of matrix H.
    Eigen::MatrixXf M;
    // z: Measurement vector. [4,1].
    Eigen::VectorXf z;
    /* The following variables are intermediate variables used in calculations
     */
    // K: Kalman gain. [7,4].
    Eigen::MatrixXf K;
    // y: Measurement residual. [4,1].
    Eigen::MatrixXf y;
    // S: Measurement residual covariance.
    Eigen::MatrixXf S;
    // SI: Transpose of measurement residual covariance (simplified for
    // subsequent calculations).
    Eigen::MatrixXf SI;
    // Identity matrix of size [dim_x,dim_x], used for convenient calculations.
    // This cannot be changed.
    const Eigen::MatrixXf I;
    // There will always be a copy of x, P after predict() is called.
    // If there is a need to assign values between two Eigen matrices, the
    // precondition is that they should be initialized properly, as this ensures
    // that the number of columns and rows are compatible.
    Eigen::VectorXf x_prior;
    Eigen::MatrixXf P_prior;
    // there will always be a copy of x,P after update() is called
    Eigen::VectorXf x_post;
    Eigen::MatrixXf P_post;
    // Observation history. update() appends one entry per call (an empty vector
    // when there was no observation).
    //
    // Only the tail is kept. Upstream accumulates forever, which is harmless on a
    // 30-60 second MOT clip but not in a 24/7 pipeline, where one immortal track
    // adds an entry every frame. Only unfreeze() reads the contents, and it needs
    // just the last two non-null observations and the index distance between them
    // (`time_gap`). Both live at the tail, and the distance survives trimming.
    std::vector<Eigen::VectorXf> history_obs;
    // Total number of pushes into `history_obs`. Never decreases. Freeze/unfreeze
    // bookkeeping uses differences of this instead of the vector's length, which
    // would go quietly wrong as soon as the front is trimmed.
    std::size_t total_pushes = 0;
    // The following is newly added by ocsort.
    // Used to mark the tracking state (whether there is still a target matching
    // this trajectory), default value is false.
    bool observed = false;

    struct Data {
        Eigen::VectorXf x;
        Eigen::MatrixXf P;
        Eigen::MatrixXf Q;
        Eigen::MatrixXf B;
        Eigen::MatrixXf F;
        Eigen::MatrixXf H;
        Eigen::MatrixXf R;
        float _alpha_sq = 1.;
        Eigen::MatrixXf M;
        Eigen::VectorXf z;
        Eigen::MatrixXf K;
        Eigen::MatrixXf y;
        Eigen::MatrixXf S;
        Eigen::MatrixXf SI;
        Eigen::VectorXf x_prior;
        Eigen::MatrixXf P_prior;
        Eigen::VectorXf x_post;
        Eigen::MatrixXf P_post;
        // Cumulative push count at the moment of the freeze. Upstream copies the
        // list shallowly here (list(self.history_obs), kalmanfilter.py:407 — the
        // elements are shared, only pointers are copied). Translated literally to
        // C++ that deep-copies n Eigen vectors, and a flickering track pays it
        // again at every gap (measured: per-frame cost grew 3.18x with track age
        // at a 4-frame flicker period). Between freeze and unfreeze history_obs is
        // only appended to (the push_back in KalmanFilterNew::update is the only
        // change), so the snapshot is exactly a prefix — remembering the count is
        // enough and copies nothing.
        //
        // The count is used rather than the vector's length because the history is
        // now trimmed at the front, so a length means something different at
        // different times. unfreeze() only needs the difference — how many entries
        // were appended after the freeze — and that is unaffected by trimming.
        //
        // A 0 here does not distinguish "nothing at freeze time" from "no freeze
        // happened", and does not need to (review note, e5ae47d): validity comes
        // from IsInitialized below, which unfreeze() checks first and returns on.
        // Reaching this value at all means a freeze preceded it.
        std::size_t pushes_at_freeze = 0;
        bool observed = false;
        // The following is to determine whether the data has been saved due to
        // freezing.
        bool IsInitialized = false;
    };
    struct Data attr_saved;
};

} // namespace ocsort

#endif // OC_SORT_CPP_KALMANFILTER_HPP