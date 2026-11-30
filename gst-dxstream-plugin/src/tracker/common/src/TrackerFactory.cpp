/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#include "../include/TrackerFactory.hpp"
#include "../../OC_SORT/include/OCSort.hpp"
#include <memory>
#include <stdexcept>

std::unique_ptr<Tracker>
TrackerFactory::createTracker(const std::string &trackerType) {
    if (trackerType == "OC_SORT") {
        return std::make_unique<ocsort::OCSort>();
    } else {
        throw std::invalid_argument("Unknown tracker type: " + trackerType);
    }
}