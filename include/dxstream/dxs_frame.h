#pragma once
#include <stdbool.h>
#include <gst/gst.h>
#include <dxstream/dxs_export.h>
#include <dxstream/dxs_types.h>
#include <dxstream/dxs_object.h>

G_BEGIN_DECLS

#define DXS_FRAME_META_API_TYPE (dxs_frame_meta_api_get_type())
DXS_API GType dxs_frame_meta_api_get_type(void) DXS_NOEXCEPT;
DXS_API const GstMetaInfo *dxs_frame_meta_get_info(void) DXS_NOEXCEPT;

/* Set by a primary dxinfer on frames it passed without detection results (interval or roi skip,
 * no caps, preprocess or postprocess error, failed request): trackers should only predict. */
#define DXS_FRAME_FLAG_NOT_INFERRED (1u << 0)

/* Opaque data follows: never allocate, copy or take sizeof. */
typedef struct dxs_frame {
    GstMeta meta;
    uint32_t stream_id;
    uint32_t flags; /* DXS_FRAME_FLAG_* */
} dxs_frame_t;

DXS_API dxs_frame_t *dxs_buffer_get_frame_meta(GstBuffer *buf) DXS_NOEXCEPT;
DXS_API dxs_frame_t *dxs_buffer_get_or_add_frame_meta(GstBuffer *buf) DXS_NOEXCEPT;

/* Source ID: the user's name for the input (dxinputselector sink pad source-id), e.g. a camera
 * name. set copies it, NULL or "" clears it. get returns NULL when unset; the string stays valid
 * until the source ID is set again or the frame is freed. Copies keep it; merge fills an unset dst. */
DXS_API bool dxs_frame_set_source_id(dxs_frame_t *f, const char *source_id) DXS_NOEXCEPT;
DXS_API const char *dxs_frame_get_source_id(const dxs_frame_t *f) DXS_NOEXCEPT;

DXS_API uint32_t dxs_frame_get_num_objects(const dxs_frame_t *f) DXS_NOEXCEPT;
DXS_API dxs_object_t *dxs_frame_get_object(const dxs_frame_t *f, uint32_t i) DXS_NOEXCEPT;
DXS_API dxs_object_t *dxs_frame_add_object(dxs_frame_t *f) DXS_NOEXCEPT;
DXS_API bool dxs_frame_remove_object(dxs_frame_t *f, dxs_object_t *o) DXS_NOEXCEPT;

/* Merges a tee branch of the same buffer into dst. Objects are paired by origin: dst values win
 * and only empty dst fields are filled from src; src-only objects are deep copied and appended.
 * Attributes, user meta and tensors of the frame and of paired objects are united: src items not
 * already in dst (added after the split) are deep copied and appended. Flags are OR'ed; an unset
 * dst source ID takes src's. */
DXS_API bool dxs_frame_merge_objects(dxs_frame_t *dst, const dxs_frame_t *src) DXS_NOEXCEPT;

DXS_API bool dxs_frame_set_seg_map(dxs_frame_t *f, const uint8_t *data, uint32_t width,
                                   uint32_t height, dxs_rect_t area) DXS_NOEXCEPT;
DXS_API const uint8_t *dxs_frame_get_seg_map(const dxs_frame_t *f, uint32_t *width,
                                             uint32_t *height, dxs_rect_t *area) DXS_NOEXCEPT;

DXS_API bool dxs_frame_set_depth_map(dxs_frame_t *f, const float *data, uint32_t width,
                                     uint32_t height, dxs_rect_t area) DXS_NOEXCEPT;
DXS_API const float *dxs_frame_get_depth_map(const dxs_frame_t *f, uint32_t *width,
                                             uint32_t *height, dxs_rect_t *area) DXS_NOEXCEPT;

DXS_API bool dxs_frame_add_user_meta(dxs_frame_t *f, uint32_t type, gpointer data,
                                     GBoxedCopyFunc copy, GDestroyNotify free_fn) DXS_NOEXCEPT;
DXS_API uint32_t dxs_frame_get_num_user_meta(const dxs_frame_t *f) DXS_NOEXCEPT;
DXS_API gpointer dxs_frame_get_user_meta(const dxs_frame_t *f, uint32_t i,
                                         uint32_t *type) DXS_NOEXCEPT;

/* Appends a classification result; name is copied, NULL means no name. */
DXS_API bool dxs_frame_add_attribute(dxs_frame_t *f, uint32_t inference_id, int32_t label,
                                     float score, const char *name) DXS_NOEXCEPT;
DXS_API uint32_t dxs_frame_get_num_attributes(const dxs_frame_t *f) DXS_NOEXCEPT;
/* Attributes are in insertion order; out pointers may be NULL. *name is NULL when unnamed and
 * stays valid until the frame is changed or freed. */
DXS_API bool dxs_frame_get_attribute(const dxs_frame_t *f, uint32_t i, uint32_t *inference_id,
                                     int32_t *label, float *score,
                                     const char **name) DXS_NOEXCEPT;

G_END_DECLS
