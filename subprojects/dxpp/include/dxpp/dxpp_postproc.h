/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
#include <dxpp/dxpp_types.h>

#if defined(_WIN32)
#  define DXPP_EXPORT __declspec(dllexport)
#else
#  define DXPP_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Postprocess .so, loaded by path (DX-Stream: dxinfer library-file-path) at READY.
 * create: once; config_json is the user params as a JSON object or "{}". m->outputs has
 *   shapes only. 0 = success. On failure *ctx may be set so last_error can tell why; it is
 *   then destroyed.
 * process: once per frame with the model outputs (n = m->n_outputs, same order). *out and
 *   everything it points to stay valid until the next process or destroy. One ctx is never
 *   called from two threads at once. Nonzero drops that frame's result.
 * Coordinates are model input pixels (m->in_w x m->in_h); the host maps them to the frame.
 * DX-Stream primary: objects, classifications (all n_cls, as frame attributes) and SEG/DEPTH
 *   maps go to the frame. Secondary (target object T): objects are added as new objects in
 *   frame coordinates, classifications become T's attributes (T's label and score are not
 *   changed), feat goes to T; maps are ignored.
 * extra: the result extra is attached to the frame (primary) or T (secondary) as user meta of
 *   type extra_type, an object extra to the object made from it. The host copies extra_size
 *   bytes; extra is borrowed like everything else.
 * struct_size: set it to sizeof in every table, result and object; the host accepts any size
 *   from 4.0.0 up to its own (ABI contract in dxpp_types.h), so a 4.0 .so keeps working. */

typedef struct {
    uint32_t struct_size;
    uint32_t n_objects;
    const dxpp_object_view_t *objects; /* stride objects[0].struct_size, all the same */
    uint32_t n_cls;                    /* classification, best first */
    const int32_t *cls_label;
    const float *cls_score;
    uint32_t n_feat;                   /* embedding */
    const float *feat;
    uint32_t n_maps;                   /* DXPP_MAP_SEG / DXPP_MAP_DEPTH over the model input */
    const dxpp_map_view_t *maps;
    uint32_t n_labels;                 /* names of label ids, may be 0 */
    const char *const *labels;
    uint32_t extra_type;               /* user-defined, 0 = none */
    uint32_t extra_size;               /* bytes */
    const void *extra;                 /* borrowed, valid until next process/destroy */
} dxpp_result_view_t;

typedef struct {
    uint32_t struct_size; /* sizeof(dxpp_postproc_t) */
    int (*create)(const dxpp_model_view_t *m, const char *config_json, void **ctx);
    int (*process)(void *ctx, const dxpp_tensor_view_t *in, uint32_t n,
                   const dxpp_result_view_t **out);
    void (*destroy)(void *ctx);
    const char *(*last_error)(void *ctx);
} dxpp_postproc_t;

typedef const dxpp_postproc_t *(*dxpp_postproc_entry_fn)(void);

DXPP_EXPORT const dxpp_postproc_t *dxpp_postproc_entry(void);

#ifdef __cplusplus
}
#endif
