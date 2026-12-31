#pragma once
#include <stdbool.h>
#include <gst/gst.h>
#include <dxstream/dxs_export.h>
#include <dxstream/dxs_types.h>

G_BEGIN_DECLS

/* Set by dxtracker on objects it appended from track prediction only (no detection matched). */
#define DXS_OBJECT_FLAG_PREDICTED (1u << 0)

/* Opaque data follows: never allocate, copy or take sizeof. */
typedef struct dxs_object {
    dxs_rect_t box;
    float confidence;
    int32_t label;
    uint64_t track_id;
    uint32_t inference_id; /* id of the dxinfer that created the object, 0 if added by the app */
    uint32_t flags;        /* DXS_OBJECT_FLAG_*; 0 by default */
} dxs_object_t;

DXS_API bool dxs_object_set_label_name(dxs_object_t *o, const char *name) DXS_NOEXCEPT;
DXS_API const char *dxs_object_get_label_name(const dxs_object_t *o) DXS_NOEXCEPT;

DXS_API bool dxs_object_set_keypoints(dxs_object_t *o, const dxs_point_t *pts,
                                      uint32_t n) DXS_NOEXCEPT;
DXS_API const dxs_point_t *dxs_object_get_keypoints(const dxs_object_t *o,
                                                    uint32_t *n) DXS_NOEXCEPT;

DXS_API bool dxs_object_set_obb(dxs_object_t *o, float cx, float cy, float w, float h,
                                float angle) DXS_NOEXCEPT;
DXS_API bool dxs_object_get_obb(const dxs_object_t *o, float *cx, float *cy, float *w, float *h,
                                float *angle) DXS_NOEXCEPT;

DXS_API bool dxs_object_set_feature(dxs_object_t *o, uint32_t inference_id, const float *v,
                                    uint32_t n) DXS_NOEXCEPT;
DXS_API const float *dxs_object_get_feature(const dxs_object_t *o, uint32_t inference_id,
                                            uint32_t *n) DXS_NOEXCEPT;
DXS_API uint32_t dxs_object_get_num_features(const dxs_object_t *o) DXS_NOEXCEPT;
DXS_API const float *dxs_object_get_feature_at(const dxs_object_t *o, uint32_t i,
                                               uint32_t *inference_id, uint32_t *n) DXS_NOEXCEPT;

DXS_API bool dxs_object_set_mask(dxs_object_t *o, const uint8_t *data, uint32_t width,
                                 uint32_t height) DXS_NOEXCEPT;
DXS_API const uint8_t *dxs_object_get_mask(const dxs_object_t *o, uint32_t *width,
                                           uint32_t *height) DXS_NOEXCEPT;

DXS_API bool dxs_object_add_user_meta(dxs_object_t *o, uint32_t type, gpointer data,
                                      GBoxedCopyFunc copy, GDestroyNotify free_fn) DXS_NOEXCEPT;
DXS_API uint32_t dxs_object_get_num_user_meta(const dxs_object_t *o) DXS_NOEXCEPT;
DXS_API gpointer dxs_object_get_user_meta(const dxs_object_t *o, uint32_t i,
                                          uint32_t *type) DXS_NOEXCEPT;

/* Appends a classification result; name is copied, NULL means no name. */
DXS_API bool dxs_object_add_attribute(dxs_object_t *o, uint32_t inference_id, int32_t label,
                                      float score, const char *name) DXS_NOEXCEPT;
DXS_API uint32_t dxs_object_get_num_attributes(const dxs_object_t *o) DXS_NOEXCEPT;
/* Attributes are in insertion order; out pointers may be NULL. *name is NULL when unnamed and
 * stays valid until the object is changed or freed. */
DXS_API bool dxs_object_get_attribute(const dxs_object_t *o, uint32_t i, uint32_t *inference_id,
                                      int32_t *label, float *score,
                                      const char **name) DXS_NOEXCEPT;

G_END_DECLS
