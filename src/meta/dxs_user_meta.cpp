#include <mutex>
#include <set>
#include "dxs_meta_priv.h"

dxs_user_list_t::~dxs_user_list_t()
{
    clear();
}

void dxs_user_list_t::clear()
{
    for (const dxs_user_t &u : items)
        if (u.free_fn)
            u.free_fn(u.data);
    items.clear();
}

void dxs_user_list_add(dxs_user_list_t *list, uint32_t type, gpointer data,
                       GBoxedCopyFunc copy, GDestroyNotify free_fn)
{
    list->items.push_back(dxs_user_t{ dxs_meta_next_uid(), type, data, copy, free_fn });
}

static void warn_no_copy(uint32_t type) noexcept
{
    static std::mutex lock;
    static std::set<uint32_t> warned;
    bool first = true;
    try {
        std::lock_guard<std::mutex> guard(lock);
        first = warned.insert(type).second;
    } catch (...) {
    }
    dxs_meta_debug_init();
    if (first)
        GST_CAT_WARNING(dxs_meta_debug, "user meta type %u has no copy func, dropped on copy",
                        type);
    else
        GST_CAT_DEBUG(dxs_meta_debug, "user meta type %u dropped on copy", type);
}

/* Copies one item through its copy func, keeping the uid; false when it is dropped. */
static bool copy_item(const dxs_user_t &u, dxs_user_t *out) noexcept
{
    if (!u.copy) {
        warn_no_copy(u.type);
        return false;
    }
    gpointer data = u.copy(u.data);
    if (!data) {
        dxs_meta_debug_init();
        GST_CAT_DEBUG(dxs_meta_debug, "user meta type %u copy returned NULL, dropped", u.type);
        return false;
    }
    *out = u;
    out->data = data;
    return true;
}

/* Copying calls each item's copy func; items without one, or whose copy fails, are dropped. */
dxs_user_list_t::dxs_user_list_t(const dxs_user_list_t &src)
{
    try {
        items.reserve(src.items.size());
        for (const dxs_user_t &u : src.items) {
            dxs_user_t c;
            if (copy_item(u, &c))
                items.push_back(c);
        }
    } catch (...) {
        clear(); /* destructor does not run when a constructor throws */
        throw;
    }
}

dxs_user_list_t &dxs_user_list_t::operator=(const dxs_user_list_t &src)
{
    dxs_user_list_t tmp(src);
    items.swap(tmp.items);
    return *this;
}

void dxs_user_list_union(dxs_user_list_t *dst, const dxs_user_list_t &src)
{
    dst->items.reserve(dst->items.size() + src.items.size()); /* push_back below must not throw */
    for (const dxs_user_t &u : src.items) {
        dxs_user_t c;
        if (!dxs_has_uid(dst->items, u.uid, [](const dxs_user_t &x) { return x.uid; }) &&
            copy_item(u, &c))
            dst->items.push_back(c);
    }
}

gpointer dxs_user_list_get(const dxs_user_list_t &list, uint32_t i, uint32_t *type)
{
    if (i >= list.items.size())
        return nullptr;
    const dxs_user_t &u = list.items[i];
    if (type)
        *type = u.type;
    return u.data;
}

bool dxs_object_add_user_meta(dxs_object_t *o, uint32_t type, gpointer data,
                              GBoxedCopyFunc copy, GDestroyNotify free_fn) noexcept
{
    g_return_val_if_fail(o != nullptr && data != nullptr, false);
    return dxs_guard(false, "dxs_object_add_user_meta", [&] {
        dxs_user_list_add(&OBJ(o)->user, type, data, copy, free_fn);
        return true;
    });
}

uint32_t dxs_object_get_num_user_meta(const dxs_object_t *o) noexcept
{
    g_return_val_if_fail(o != nullptr, 0);
    return static_cast<uint32_t>(COBJ(o)->user.items.size());
}

gpointer dxs_object_get_user_meta(const dxs_object_t *o, uint32_t i, uint32_t *type) noexcept
{
    g_return_val_if_fail(o != nullptr, nullptr);
    return dxs_user_list_get(COBJ(o)->user, i, type);
}
