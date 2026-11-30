/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#pragma once

#include "preprocessor.h"

// Forward declaration already done in preprocessor.h

class PreprocessorFactory {
public:
    static std::shared_ptr<Preprocessor> create_preprocessor(GstDxPreprocess *element);
};