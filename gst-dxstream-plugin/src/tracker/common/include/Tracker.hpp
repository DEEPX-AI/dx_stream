/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#pragma once

#include <eigen3/Eigen/Dense>
#include <map>
#include <vector>

class Tracker {
  public:
    virtual void init(const std::map<std::string, std::string, std::less<>> &params) = 0;
    virtual std::vector<Eigen::RowVectorXf>
    update(const Eigen::MatrixXf dets) = 0;
    virtual ~Tracker() = default;
};