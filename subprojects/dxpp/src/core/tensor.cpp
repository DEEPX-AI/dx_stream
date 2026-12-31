/* SPDX-License-Identifier: MIT */
#include "core/tensor.h"
#include <stdexcept>

namespace dxpp {

void require(bool ok, const std::string &msg)
{
    if (!ok)
        throw std::runtime_error(msg);
}

size_t num_elements(const dxpp_tensor_view_t &t)
{
    size_t n = 1;
    for (uint32_t k = 0; k < t.rank; k++)
        n *= t.dims[k];
    return n;
}

const uint8_t *elem_ptr(const dxpp_tensor_view_t &t, size_t linear)
{
    size_t off = 0;
    for (uint32_t k = t.rank; k-- > 0;) {
        off += (linear % t.dims[k]) * t.strides[k];
        linear /= t.dims[k];
    }
    return static_cast<const uint8_t *>(t.data) + off;
}

bool leading_ones(const dxpp_tensor_view_t &t, uint32_t keep)
{
    if (t.rank < keep || t.rank > 4)
        return false;
    for (uint32_t k = 0; k < t.rank; k++)
        if (k < t.rank - keep ? t.dims[k] != 1 : t.dims[k] == 0)
            return false;
    return true;
}

Rows rows_of(const dxpp_tensor_view_t &t)
{
    require(t.rank >= 2, "tensor needs at least 2 axes");
    uint32_t r = t.rank;
    return Rows{ static_cast<const uint8_t *>(t.data), t.dims[r - 2], t.dims[r - 1],
                 t.strides[r - 2], t.strides[r - 1] };
}

Planes planes_of(const dxpp_tensor_view_t &t)
{
    require(t.rank >= 3, "tensor needs at least 3 axes");
    uint32_t r = t.rank;
    return Planes{ static_cast<const uint8_t *>(t.data), t.dims[r - 3], t.dims[r - 2],
                   t.dims[r - 1], t.strides[r - 3], t.strides[r - 2], t.strides[r - 1] };
}

}
