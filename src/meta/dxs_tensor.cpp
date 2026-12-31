#include <cstring>
#include "dxs_meta_priv.h"

constexpr uint32_t MAX_RANK = 8;

struct dxs_tensor {
    uint64_t uid;
    uint32_t inference_id;
    std::optional<std::string> name;
    uint32_t dtype;
    uint32_t rank;
    uint32_t dims[MAX_RANK];
    std::vector<uint8_t> data;
};

/* out of line: dxs_tensor is complete only here */
dxs_tensor_list_t::dxs_tensor_list_t() = default;
dxs_tensor_list_t::~dxs_tensor_list_t() = default;

void dxs_tensor_list_t::clear()
{
    items.clear();
}

bool dxs_tensor_list_add(dxs_tensor_list_t *list, uint32_t inference_id, const char *name,
                         uint32_t dtype, const uint32_t *dims, uint32_t rank, const void *data,
                         size_t size) noexcept
{
    g_return_val_if_fail(dims != nullptr && rank > 0 && rank <= MAX_RANK, false);
    g_return_val_if_fail(data != nullptr && size > 0, false);
    return dxs_guard(false, "dxs_tensor_list_add", [&] {
        auto t = std::make_unique<dxs_tensor_t>();
        t->uid = dxs_meta_next_uid();
        t->inference_id = inference_id;
        if (name)
            t->name = name;
        t->dtype = dtype;
        t->rank = rank;
        std::memcpy(t->dims, dims, rank * sizeof(*dims));
        const uint8_t *p = static_cast<const uint8_t *>(data);
        t->data.assign(p, p + size);
        list->items.push_back(std::move(t));
        return true;
    });
}

dxs_tensor_list_t::dxs_tensor_list_t(const dxs_tensor_list_t &src)
{
    for (const auto &t : src.items)
        items.push_back(std::make_unique<dxs_tensor_t>(*t));
}

dxs_tensor_list_t &dxs_tensor_list_t::operator=(const dxs_tensor_list_t &src)
{
    dxs_tensor_list_t tmp(src);
    items.swap(tmp.items);
    return *this;
}

void dxs_tensor_list_union(dxs_tensor_list_t *dst, const dxs_tensor_list_t &src)
{
    for (const auto &t : src.items)
        if (!dxs_has_uid(dst->items, t->uid,
                         [](const std::unique_ptr<dxs_tensor_t> &x) { return x->uid; }))
            dst->items.push_back(std::make_unique<dxs_tensor_t>(*t));
}

const dxs_tensor_t *dxs_tensor_list_get(const dxs_tensor_list_t &list, uint32_t inference_id,
                                        uint32_t i, uint32_t *count)
{
    uint32_t n = 0;
    const dxs_tensor_t *hit = nullptr;
    for (const auto &t : list.items) {
        if (t->inference_id != inference_id)
            continue;
        if (n++ == i)
            hit = t.get();
    }
    if (count)
        *count = n;
    return hit;
}

const char *dxs_tensor_get_name(const dxs_tensor_t *t) noexcept
{
    g_return_val_if_fail(t != nullptr, nullptr);
    return t->name ? t->name->c_str() : nullptr;
}

uint32_t dxs_tensor_get_dtype(const dxs_tensor_t *t) noexcept
{
    g_return_val_if_fail(t != nullptr, 0);
    return t->dtype;
}

const uint32_t *dxs_tensor_get_dims(const dxs_tensor_t *t, uint32_t *rank) noexcept
{
    g_return_val_if_fail(t != nullptr, nullptr);
    if (rank)
        *rank = t->rank;
    return t->dims;
}

const void *dxs_tensor_get_data(const dxs_tensor_t *t, size_t *size) noexcept
{
    g_return_val_if_fail(t != nullptr, nullptr);
    if (size)
        *size = t->data.size();
    return t->data.data();
}
