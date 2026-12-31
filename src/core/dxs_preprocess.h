#pragma once
#include <stddef.h>
#include <stdint.h>
#include "dxs_status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Preprocess ABI (dxs_module_info_t.pre and the built-in libyuv / custom preprocessors).
 * C only; GstObject appears only as the opaque log target. Stages: A element READY, B caps, C first buffer of a stream,
 * D per frame / object, E teardown. Caps queries may call available and probe
 * before streaming. The streaming thread owns each live transform context. */

struct _GstObject;

typedef struct { int x, y, w, h; } dxs_recti_t;
typedef struct { dxs_recti_t src, dst; } dxs_placement_t; /* rect read, rect written */

/* where the frame lives */
typedef enum {
    DXS_MEM_CPU = 0,    /* mapped planes; fd[] set when the memory is a dmabuf */
    DXS_MEM_VNPU = 1,   /* vnpu device frame (memory:DXVnpu) */
    DXS_MEM_DMABUF = 2, /* dmabuf not mapped for the CPU (tiled, memory:DMABuf): fd[] only */
} dxs_mem_t;
#define DXS_MEM_BIT(m) (1u << (m))

typedef enum {
    DXS_PIX_NV12,
    DXS_PIX_I420,
    DXS_PIX_RGB,
    DXS_PIX_BGR,
} dxs_pix_t;

typedef enum {
    DXS_MATRIX_BT601,
    DXS_MATRIX_BT709,
    DXS_MATRIX_BT2020,
} dxs_matrix_t;

#define DXS_MAX_PLANES 3

/* One frame as the memory adapter sees it. In B (caps only) the layout fields are 0 /
 * NULL / -1 and width / height are 0 when the caps leave them open; probe then checks what
 * caps alone can tell. */
typedef struct {
    uint32_t format; /* dxs_pix_t */
    uint32_t width, height;
    uint32_t mem;            /* dxs_mem_t */
    uint32_t matrix;         /* dxs_matrix_t, YUV -> RGB */
    uint32_t full_range;     /* YUV range */
    uint32_t n_planes;
    const uint8_t *data[DXS_MAX_PLANES]; /* DXS_MEM_CPU */
    uint32_t stride[DXS_MAX_PLANES];     /* bytes */
    int fd[DXS_MAX_PLANES];              /* dmabuf or -1 */
    uint64_t offset[DXS_MAX_PLANES];     /* byte offset of the plane in fd */
    void *handle;                        /* DXS_MEM_VNPU: dxvnpu_buffer_t, one relay claimed */
    int32_t device;                      /* DXS_MEM_VNPU */
    uint32_t slice_height;               /* DXS_MEM_VNPU: rows before the UV plane */
    uint64_t modifier;                   /* DXS_MEM_DMABUF: DRM format modifier, 0 linear */
} dxs_src_frame_t;

/* Transform destination kinds. Only the first three feed an inference path. */
typedef enum {
    DXS_IN_ADDR = 0, /* CPU address */
    DXS_IN_FD = 1,   /* dmabuf fd + offset, CPU address too */
    DXS_IN_VNPU = 2, /* backend slot the vnpu preprocessor fills (proc -> infer on device) */
    DXS_OUT_FRAME = 3, /* mapped video planes in dst->slot, format in cfg.color */
    DXS_OUT_DEVICE = 4, /* dst->slot points to dxs_device_output_t */
} dxs_in_kind_t;

typedef struct {
    uint32_t relays;
    void *memory; /* on success, one owned GstMemory reference */
} dxs_device_output_t;

typedef struct {
    uint8_t *data[DXS_MAX_PLANES];
    uint32_t stride[DXS_MAX_PLANES];
} dxs_dst_frame_t;
#define DXS_IN_BIT(k) (1u << (k))
/* the order dxinfer tries input kinds in: no copy first */
#define DXS_IN_KIND_ORDER { DXS_IN_VNPU, DXS_IN_FD, DXS_IN_ADDR }

/* Opaque path spec: made by a preprocessor's create, read only by the inference backend of
 * the same module. dxinfer passes it on without looking. size 0: none. */
#define DXS_PATH_SPEC_MAX 128
typedef struct {
    uint32_t size;
    uint8_t bytes[DXS_PATH_SPEC_MAX];
} dxs_path_spec_t;

/* Borrowed destination. For OUT_FRAME, slot is the complete plane layout and
 * data aliases plane 0. OUT_DEVICE transfers one memory reference to the caller.
 * Tensor layouts and the ops table keep their ABI. New paths require dst_kinds. */
typedef struct {
    uint64_t token;
    uint32_t kind;   /* dxs_in_kind_t of the path */
    void *data;      /* ADDR, FD or OUT_FRAME plane 0 */
    int fd;          /* DXS_IN_FD */
    uint64_t offset; /* DXS_IN_FD: byte offset of the tensor in fd */
    uint64_t size;   /* bytes */
    void *slot;      /* DXS_IN_VNPU: backend private. See DXS_OUT_* for video. */
} dxs_in_buf_t;

typedef enum {
    DXS_COLOR_RGB,
    DXS_COLOR_BGR,
    DXS_COLOR_NV12,
    DXS_COLOR_I420,
} dxs_color_t;

/* Everything a preprocessor needs besides the frame. Fixed after A except crop. */
typedef struct {
    uint32_t width, height;   /* output dimensions */
    uint32_t row_stride;      /* tensor row pitch or video plane 0 pitch */
    uint64_t size;            /* tensor size or video plane 0 storage */
    uint32_t color;           /* dxs_color_t, ignored for 1 channel (gray) */
    uint32_t keep_ratio;      /* centered letterbox */
    uint32_t pad_value;       /* letterbox fill per channel */
    float mean[3], std[3];    /* float32 model input: (pixel - mean) / std per channel */
    uint32_t secondary;       /* crops are object boxes */
    uint32_t min_w, min_h;    /* smallest crop run gets (secondary: object filter) */
    dxs_recti_t crop;         /* primary fixed roi, w == 0: whole frame */
    const void *model;        /* dxs_model_info_t of the loaded model */
    const char *library;      /* custom preprocessor .so, NULL: none */
    const char *config;       /* custom preprocessor config (JSON), NULL: none */
    int32_t device;           /* inference device (dxinfer device-id), -1: any */
    struct _GstObject *log;   /* element the lines are logged for (not reffed), NULL: none */
} dxs_pre_cfg_t;

/* who the target is, for preprocessors that need more than the crop (custom) */
typedef struct {
    uint32_t stream_id;
    uint64_t track_id;  /* 0: none */
    const void *object; /* dxs_object_view_t of the object, secondary only */
} dxs_pre_target_t;

typedef struct dxs_pre dxs_pre_t;

typedef struct {
    const char *name;
    uint32_t src_mems;  /* DXS_MEM_BIT set read */
    uint32_t dst_kinds; /* DXS_IN_BIT set written */
    /* A: usable on this machine for this mode. NULL: always. NOT_FOUND / FORMAT: the device
     * is absent / the mode is not supported (logged); other errors: the device is there but
     * unusable (the element posts a WARNING) */
    int (*available)(uint32_t secondary, char msg[DXS_MSG_LEN]);
    /* B and C: DXS_OK when create + run would work for frames like f writing kind */
    int (*probe)(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                 char msg[DXS_MSG_LEN]);
    /* C: per stream. spec: path spec for open_path (left size 0 when none) */
    int (*create)(const dxs_src_frame_t *f, const dxs_pre_cfg_t *cfg, uint32_t kind,
                  dxs_pre_t **out, dxs_path_spec_t *spec, char msg[DXS_MSG_LEN]);
    /* D: synchronous. crop is clipped to the frame (NULL: cfg crop or whole frame).
     * Writes the negotiated tensor or video layout; pl gets the rect read and the rect written.
     * DXS_ERR_FORMAT: this target cannot be done, nothing written, the stream goes on. */
    int (*run)(dxs_pre_t *p, const dxs_src_frame_t *f, const dxs_recti_t *crop,
               const dxs_pre_target_t *target, const dxs_in_buf_t *dst, dxs_placement_t *pl,
               char msg[DXS_MSG_LEN]);
    void (*destroy)(dxs_pre_t *p);
} dxs_preprocess_ops_t;

#ifdef __cplusplus
}
#endif
