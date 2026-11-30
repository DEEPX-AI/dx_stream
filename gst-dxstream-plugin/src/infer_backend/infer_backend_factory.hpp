/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#pragma once

#include "infer_backend.hpp"
#include <memory>

enum class BackendType { AUTO = 0, DXRT = 1, DXVNPU = 2 };

class InferBackendFactory {
public:
    static std::unique_ptr<IInferBackend> Create(BackendType type);
};
