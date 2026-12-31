#pragma once
#include <stdint.h>

#define DXS_LABEL_NONE (-1)
#define DXS_TRACK_ID_NONE 0
#define DXS_MAX_RANK 8

typedef struct { float x1, y1, x2, y2; } dxs_rect_t;
typedef struct { float x, y, z, score; } dxs_point_t;

typedef enum {
    DXS_DTYPE_NONE = 0,
    DXS_DTYPE_F32,
    DXS_DTYPE_U8,
    DXS_DTYPE_I8,
    DXS_DTYPE_U16,
    DXS_DTYPE_I16,
    DXS_DTYPE_I32,
    DXS_DTYPE_I64,
    DXS_DTYPE_U32,
    DXS_DTYPE_U64,
    DXS_DTYPE_BBOX,
    DXS_DTYPE_FACE,
    DXS_DTYPE_POSE,
    DXS_DTYPE_F16,
} dxs_dtype_t;

/* Plain C views passed to user .so (dxs_preproc.h; dxpp/dxpp_types.h has same-layout copies
 * for postprocess .so). They are borrowed: valid only for the call or lifetime the header
 * states.
 * ABI contract (4.x), for every struct that starts with struct_size:
 * - It only grows at the end; existing fields never move. Whoever fills it sets struct_size
 *   to sizeof in the header it was built against.
 * - The host accepts a .so struct_size from the 4.0.0 size up to the host's sizeof: it reads
 *   the fields struct_size covers and takes the rest as 0 / NULL. 0, smaller than 4.0.0 or
 *   larger than the host's sizeof (a .so built for a newer DX-Stream) is rejected.
 * - A .so reading a host struct reads a field added after 4.0.0 only when struct_size covers
 *   it: s->struct_size >= offsetof(type, field) + sizeof s->field.
 * - An array has the stride of its filler's struct_size, the same for every element:
 *   element i is at (const char *)a + i * a[0].struct_size.
 * Structs without struct_size do not change in 4.x. A new major version needs a rebuild. */

typedef struct {
    const char *name;
    const void *data;                /* NULL in dxs_model_view_t */
    uint32_t dtype;                  /* dxs_dtype_t */
    uint32_t rank;
    uint32_t dims[DXS_MAX_RANK];
    uint32_t strides[DXS_MAX_RANK];  /* bytes */
} dxs_tensor_view_t;

typedef struct {
    uint32_t struct_size;
    uint32_t in_w, in_h;             /* model input pixels */
    uint32_t n_outputs;
    const dxs_tensor_view_t *outputs; /* shapes only, data NULL */
} dxs_model_view_t;

enum {
    DXS_MAP_SEG = 1,   /* uint8_t class per pixel */
    DXS_MAP_DEPTH = 2, /* float per pixel */
    DXS_MAP_MASK = 3,  /* uint8_t 0 or 255, covers the object box */
};

typedef struct {
    uint32_t kind; /* DXS_MAP_* */
    uint32_t w, h;
    uint32_t stride; /* bytes */
    const void *data;
} dxs_map_view_t;

typedef struct {
    uint32_t struct_size;
    dxs_rect_t box;
    float score;
    int32_t label;               /* DXS_LABEL_NONE: none */
    uint32_t n_kpts;
    const dxs_point_t *kpts;
    const float *obb;            /* cx, cy, w, h, angle (radians), or NULL */
    const dxs_map_view_t *mask;  /* DXS_MAP_MASK, or NULL */
    uint32_t n_feat;
    const float *feat;
    uint32_t extra_type;         /* user-defined, 0 = none; always 0 in preprocess */
    uint32_t extra_size;         /* bytes */
    const void *extra;           /* borrowed */
} dxs_object_view_t;

/* PPU output records (DXS_DTYPE_BBOX / FACE / POSE tensors, dims {1, count}) */
#pragma pack(push, 4)
typedef struct {
    float x, y, w, h;
    uint8_t grid_y, grid_x, box_idx, layer_idx;
    float score;
    uint32_t label;
    uint8_t pad[4];
} dxs_ppu_bbox_t;

typedef struct {
    float x, y, w, h;
    uint8_t grid_y, grid_x, box_idx, layer_idx;
    float score;
    float kpts[5][2];
} dxs_ppu_face_t;

typedef struct {
    float x, y, w, h;
    uint8_t grid_y, grid_x, box_idx, layer_idx;
    float score;
    uint32_t label;
    float kpts[17][3];
    uint8_t pad[24];
} dxs_ppu_pose_t;
#pragma pack(pop)
