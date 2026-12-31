/* SPDX-License-Identifier: MIT */
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <dxpp/dxpp_types.h>

namespace dxpp {

void require(bool ok, const std::string &msg);
size_t num_elements(const dxpp_tensor_view_t &t);
const uint8_t *elem_ptr(const dxpp_tensor_view_t &t, size_t linear);

inline float ld_f32(const uint8_t *p)
{
    float v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

inline float f32(const dxpp_tensor_view_t &t, size_t linear)
{
    return ld_f32(elem_ptr(t, linear));
}

inline uint16_t ld_u16(const uint8_t *p)
{
    uint16_t v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

/* rank in [keep, 4], the axes before the last keep are 1 and the last keep are not empty */
bool leading_ones(const dxpp_tensor_view_t &t, uint32_t keep);

/* the last two axes: n rows of c elements (strides in bytes) */
struct Rows {
    const uint8_t *base;
    uint32_t n, c;
    size_t sn, sc;
    const uint8_t *at(uint32_t i, uint32_t j) const { return base + i * sn + j * sc; }
    float f(uint32_t i, uint32_t j) const { return ld_f32(at(i, j)); }
};
Rows rows_of(const dxpp_tensor_view_t &t);

/* the last three axes: a x b x c */
struct Planes {
    const uint8_t *base;
    uint32_t a, b, c;
    size_t sa, sb, sc;
    float f(uint32_t i, uint32_t j, uint32_t k) const
    {
        return ld_f32(base + i * sa + j * sb + k * sc);
    }
};
Planes planes_of(const dxpp_tensor_view_t &t);

}
