#pragma once
#include <stddef.h>
#include <stdint.h>
#include <dxstream/dxs_export.h>
#include <dxstream/dxs_types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* User preprocessor for dxinfer (preprocess-library-file-path), loaded at READY.
 * create: once per stream; config_json is preprocess-config or "{}". 0 = success.
 * process: once per target on the streaming thread (primary: roi or whole frame,
 *   secondary: each object that passed the filters). Write the model input into dst,
 *   laid out as dst_meta (dims, byte strides). Nonzero skips the target with a WARNING.
 * Results are mapped back with a keep-ratio centered letterbox; place the target the same way.
 * struct_size: ABI contract in dxs_types.h; a 4.0 .so keeps working on later 4.x hosts. */

#define DXS_FOURCC(a, b, c, d)                                                             \
    ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) |                                  \
     ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))
/* dxs_image_t.fourcc (GST_MAKE_FOURCC order). Planes: NV12 Y,UV; I420 Y,U,V;
 * RGB / BGR one packed plane in R,G,B / B,G,R byte order. */
#define DXS_FOURCC_NV12 DXS_FOURCC('N', 'V', '1', '2')
#define DXS_FOURCC_I420 DXS_FOURCC('I', '4', '2', '0')
#define DXS_FOURCC_RGB DXS_FOURCC('R', 'G', 'B', '3')
#define DXS_FOURCC_BGR DXS_FOURCC('B', 'G', 'R', '3')

/* source frame, borrowed: valid during process only */
typedef struct {
    uint32_t struct_size;
    uint32_t fourcc, w, h, n_planes;
    const uint8_t *data[4]; /* CPU addresses */
    uint32_t stride[4];     /* bytes */
} dxs_image_t;

/* what to preprocess */
typedef struct {
    uint32_t struct_size;
    dxs_rect_t rect;              /* frame pixels, clipped: roi or whole frame, secondary: object */
    const dxs_object_view_t *obj; /* secondary: the object in frame pixels, primary: NULL */
    uint64_t track_id;        /* 0: none */
    uint32_t stream_id;
} dxs_target_t;

typedef struct {
    uint32_t struct_size; /* sizeof(dxs_preproc_t) */
    int (*create)(const dxs_model_view_t *m, const char *config_json, void **ctx);
    int (*process)(void *ctx, const dxs_image_t *src, const dxs_target_t *t,
                   const dxs_tensor_view_t *dst_meta, void *dst);
    void (*destroy)(void *ctx);
    const char *(*last_error)(void *ctx);
} dxs_preproc_t;

typedef const dxs_preproc_t *(*dxs_preproc_entry_fn)(void);

DXS_PLUGIN_EXPORT const dxs_preproc_t *dxs_preproc_entry(void);

#ifdef __cplusplus
}
#endif
