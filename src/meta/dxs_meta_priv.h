#pragma once
#include <dxstream/dxs_c_api.h>
#include <gst/gst.h>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

GST_DEBUG_CATEGORY_EXTERN(dxs_meta_debug);

void dxs_meta_debug_init() noexcept;

/* Process-wide unique id; kept on copy so merge can tell items present before a tee. */
uint64_t dxs_meta_next_uid() noexcept;

/* Runs f(); any exception is logged and turned into `fail`. The caller gets the failure, so
 * it is a WARNING here, not an ERROR. */
template <typename R, typename F>
R dxs_guard(R fail, const char *what, F &&f) noexcept
{
    try {
        return f();
    } catch (const std::exception &e) {
        dxs_meta_debug_init();
        GST_CAT_WARNING(dxs_meta_debug, "call failed func=%s reason='%s'", what, e.what());
    } catch (...) {
        dxs_meta_debug_init();
        GST_CAT_WARNING(dxs_meta_debug, "call failed func=%s reason='unknown exception'", what);
    }
    return fail;
}

/* OBJ()/FRAME() cast the public part to the private struct, so `pub` must sit at offset 0.
 * The MSVC debug STL (_ITERATOR_DEBUG_LEVEL > 0) makes std containers non-standard-layout;
 * there offsetof is still exact and MSVC has no type-based aliasing, so the offset check holds
 * the cast. Every other build also checks standard layout. */
#if defined(_MSC_VER) && _ITERATOR_DEBUG_LEVEL > 0
#define DXS_PUB_FIRST(T) static_assert(offsetof(T, pub) == 0, #T ": pub must be first")
#else
#define DXS_PUB_FIRST(T)                                                                       \
    static_assert(std::is_standard_layout<T>::value && offsetof(T, pub) == 0,                 \
                  #T ": pub must be first")
#endif

struct dxs_map_t {
    std::vector<uint8_t> data;
    uint32_t width = 0, height = 0;
    uint32_t elem = 0;
    dxs_rect_t area = {};
};

struct dxs_feature_t {
    uint32_t id;
    std::vector<float> v;
};

struct dxs_attr_t {
    uint64_t uid;
    uint32_t inference_id;
    int32_t label;
    float score;
    std::optional<std::string> name;
};

struct dxs_user_t {
    uint64_t uid;
    uint32_t type;
    gpointer data;
    GBoxedCopyFunc copy;
    GDestroyNotify free_fn;
};

struct dxs_user_list_t {
    std::vector<dxs_user_t> items;

    dxs_user_list_t() = default;
    dxs_user_list_t(const dxs_user_list_t &src);
    dxs_user_list_t &operator=(const dxs_user_list_t &src);
    ~dxs_user_list_t();
    void clear();
};

struct dxs_tensor_list_t {
    std::vector<std::unique_ptr<dxs_tensor_t>> items;

    dxs_tensor_list_t();
    dxs_tensor_list_t(const dxs_tensor_list_t &src);
    dxs_tensor_list_t &operator=(const dxs_tensor_list_t &src);
    ~dxs_tensor_list_t();
    void clear();
};

struct dxs_object_priv_t {
    dxs_object_t pub; /* must be first */
    uint64_t id;      /* kept on copy, used by merge */
    std::optional<std::string> label_name;
    std::vector<dxs_point_t> kpts;
    bool has_obb;
    float obb[5];
    std::vector<dxs_feature_t> features;
    dxs_map_t mask;
    std::vector<dxs_attr_t> attrs;
    dxs_user_list_t user;
    dxs_tensor_list_t tensors;
};
DXS_PUB_FIRST(dxs_object_priv_t);

#define OBJ(o) (reinterpret_cast<dxs_object_priv_t *>(o))
#define COBJ(o) (reinterpret_cast<const dxs_object_priv_t *>(o))

bool dxs_map_set(dxs_map_t *m, const void *data, uint32_t w, uint32_t h, uint32_t elem) noexcept;
void dxs_map_copy(dxs_map_t *dst, const dxs_map_t *src);
void dxs_map_clear(dxs_map_t *m);

void dxs_rect_scale(dxs_rect_t *r, float sx, float sy);
void dxs_points_scale(dxs_point_t *p, uint32_t n, float sx, float sy);

dxs_object_priv_t *dxs_object_new();
dxs_object_priv_t *dxs_object_copy(const dxs_object_priv_t *src);
void dxs_object_scale(dxs_object_priv_t *o, float sx, float sy);
void dxs_object_merge(dxs_object_priv_t *dst, const dxs_object_priv_t *src);

/* Lists are tiny: a linear search is enough. */
template <typename T, typename F>
bool dxs_has_uid(const std::vector<T> &v, uint64_t uid, F uid_of)
{
    for (const T &x : v)
        if (uid_of(x) == uid)
            return true;
    return false;
}

/* Unions append deep copies of src items whose uid is not in dst; they throw, callers guard. */
bool dxs_attr_add(std::vector<dxs_attr_t> *v, uint32_t inference_id, int32_t label, float score,
                  const char *name) noexcept;
bool dxs_attr_get(const std::vector<dxs_attr_t> &v, uint32_t i, uint32_t *inference_id,
                  int32_t *label, float *score, const char **name) noexcept;
void dxs_attr_union(std::vector<dxs_attr_t> *dst, const std::vector<dxs_attr_t> &src);
void dxs_user_list_union(dxs_user_list_t *dst, const dxs_user_list_t &src);
void dxs_tensor_list_union(dxs_tensor_list_t *dst, const dxs_tensor_list_t &src);

void dxs_user_list_add(dxs_user_list_t *list, uint32_t type, gpointer data,
                       GBoxedCopyFunc copy, GDestroyNotify free_fn);
gpointer dxs_user_list_get(const dxs_user_list_t &list, uint32_t i, uint32_t *type);

bool dxs_tensor_list_add(dxs_tensor_list_t *list, uint32_t inference_id, const char *name,
                         uint32_t dtype, const uint32_t *dims, uint32_t rank, const void *data,
                         size_t size) noexcept;
const dxs_tensor_t *dxs_tensor_list_get(const dxs_tensor_list_t &list, uint32_t inference_id,
                                        uint32_t i, uint32_t *count);
