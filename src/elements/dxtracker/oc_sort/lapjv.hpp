/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 *
 * Derived from lap (https://github.com/gatagat/lap, BSD 2-Clause License,
 * Copyright (c) 2012-2025 Tomas Kazmar) as used by OC_SORT (MIT License, Copyright (c) 2021
 * Yifu Zhang). The upstream parts stay under those licenses (full texts in
 * THIRD_PARTY_NOTICES); the DEEPX notice above covers DEEPX's modifications.
 */

#ifndef OC_SORT_CPP_LAPJV_HPP
#define OC_SORT_CPP_LAPJV_HPP
#include <string>
#include <vector>

constexpr float LARGE = 1000000.0f;

#define NEW(x, t, n) \
    if ((x = (t *) malloc(sizeof(t) * (n))) == 0) { return -1; }
#define FREE(x)   \
    if (x != 0) { \
        free(x);  \
        x = 0;    \
    }
#define SWAP_INDICES(a, b)     \
    {                          \
        int_t _temp_index = a; \
        a = b;                 \
        b = _temp_index;       \
    }



using int_t = signed int;
using uint_t = unsigned int;
using cost_t = float;
using boolean = char;
enum class fp_t {
    FP_1 = 1,
    FP_2 = 2,
    FP_DYNAMIC = 3
};

int_t lapjv_internal(
    const uint_t n, cost_t* const* cost,
    int_t* x, int_t* y);

int_t lapmod_internal(
    const uint_t n, cost_t* cc, uint_t* ii, uint_t* kk,
    int_t* x, int_t* y, fp_t fp_version);

// On failure rowsol and colsol are all -1 (nothing assigned) and *error, when given, says why.
float execLapjv(const std::vector<std::vector<float>>& cost, std::vector<int>& rowsol,
    std::vector<int>& colsol, bool extend_cost, float cost_limit, bool return_cost,
    std::string* error = nullptr);
#endif//OC_SORT_CPP_LAPJV_HPP