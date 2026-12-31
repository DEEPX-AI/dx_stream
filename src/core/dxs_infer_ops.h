#pragma once
#include <stddef.h>
#include <stdint.h>
#include <dxstream/dxs_types.h>
#include "dxs_preprocess.h"
#include "dxs_status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inference backend ABI (dxs_module_info_t.ops). C only; GstObject appears only as the opaque
 * log target: lines are logged for it until unload returns, it is not reffed.
 * A: load (model) -> info. C: open_path per stream (shared by equal kind + spec, refcounted).
 * D: acquire_input -> preprocessor writes -> submit -> DONE / ERROR -> release_output.
 * E: close_path, unload. Every call but the callback comes from dxinfer threads; the
 * streaming thread does acquire / cancel / submit, the src task does release_output.
 * No call blocks long: a wait for the device is one completion or 100 ms, then DXS_ERR_AGAIN.
 * Device watch (dxs_hang.h), per device, every 100 ms: when the oldest request put on the
 * device is older than X the device is hung. Its submitted requests end at once with ERROR
 * DXS_ERR_TIMEOUT (msg: device number and no-response ms), their slots are never used again
 * (leaked: the device may still write them), and acquire_input / submit on it fail with
 * DXS_ERR_DEVICE. A request waiting before the device took it (BUSY) is not judged. */

#define DXS_TENSOR_MAX_RANK 8

typedef struct {
    const char *name;
    uint32_t dtype; /* dxs_dtype_t */
    uint32_t rank;
    uint32_t dims[DXS_TENSOR_MAX_RANK];
    uint32_t strides[DXS_TENSOR_MAX_RANK]; /* bytes */
    uint32_t elem_size;
    size_t storage;
} dxs_tensor_desc_t;

/* Fixed after load: the layouts never change per request. */
typedef struct {
    uint32_t num_inputs;
    const dxs_tensor_desc_t *inputs;
    uint32_t num_outputs;
    const dxs_tensor_desc_t *outputs;
    uint32_t in_kinds; /* DXS_IN_BIT set open_path accepts */
} dxs_model_info_t;

/* An image model input: rank 4, uint8 or float32, 1 (gray) or 3 channels. DX-RT reports
 * every layout as ND, so the shape decides: NHWC when dims[3] is 1 or 3, else NCHW when
 * dims[1] is. Strides in bytes. */
typedef struct {
    uint32_t w, h, c;
    uint32_t nchw;
    uint32_t sx, sy, sc;
} dxs_image_input_t;

/* 1: d is an image input, described in *o */
static inline int dxs_image_input(const dxs_tensor_desc_t *d, dxs_image_input_t *o)
{
    if (!d || d->rank != 4 || (d->dtype != DXS_DTYPE_U8 && d->dtype != DXS_DTYPE_F32))
        return 0;
    const uint32_t *n = d->dims, *s = d->strides;
    o->nchw = !(n[3] == 1 || n[3] == 3);
    if (o->nchw && !(n[1] == 1 || n[1] == 3))
        return 0;
    o->c = o->nchw ? n[1] : n[3];
    o->h = o->nchw ? n[2] : n[1];
    o->w = o->nchw ? n[3] : n[2];
    o->sc = o->nchw ? s[1] : s[3];
    o->sy = o->nchw ? s[2] : s[1];
    o->sx = o->nchw ? s[3] : s[2];
    return o->w && o->h;
}

/* Output k of a finished request: start (offset applied), read only, valid bytes. */
typedef struct {
    const void *data;
    size_t bytes;
} dxs_out_view_t;

typedef enum {
    DXS_INFER_DONE,
    DXS_INFER_ERROR,
} dxs_infer_event_t;

/* Backend thread, exactly once per submitted seq, DONE or ERROR, also for a hung device.
 * Record and return: no backend call inside.
 * DONE: outs has num_outputs views, valid until release_output(token). ERROR: outs NULL.
 * Either way the token stays out until release_output. */
typedef void (*dxs_infer_event_cb)(void *user, dxs_infer_event_t ev, uint64_t seq,
                                   const dxs_out_view_t *outs, int status, const char *msg);

typedef struct dxs_infer dxs_infer_t;
typedef struct dxs_path dxs_path_t;

typedef struct {
    /* device: runtime device index, -1 every device. Not present: DXS_ERR_NOT_FOUND */
    int (*load)(const char *model_path, int32_t device, dxs_infer_event_cb cb, void *user,
                struct _GstObject *log, dxs_infer_t **h, char msg[DXS_MSG_LEN]);
    const dxs_model_info_t *(*info)(dxs_infer_t *h);
    /* depth: requests that may be out on the path at once. DXS_ERR_FORMAT: kind or spec not
     * taken (next candidate) */
    int (*open_path)(dxs_infer_t *h, uint32_t kind, const dxs_path_spec_t *spec,
                     dxs_path_t **path, uint32_t *depth, char msg[DXS_MSG_LEN]);
    /* DXS_ERR_AGAIN: other paths hold the device's outputs; the call waited a short while,
     * try again (the caller's own tokens out on other paths may be what it waits for) */
    int (*acquire_input)(dxs_path_t *p, dxs_in_buf_t *buf, char msg[DXS_MSG_LEN]);
    /* unused or failed-to-submit token back */
    void (*cancel_input)(dxs_path_t *p, uint64_t token);
    /* seq strictly increasing per h; after DXS_ERR_AGAIN (device busy: one completion or
     * 100 ms waited) call again with the same token and seq. Failure: the token stays
     * acquired (cancel_input) */
    int (*submit)(dxs_path_t *p, uint64_t token, uint64_t seq, char msg[DXS_MSG_LEN]);
    /* after DONE / ERROR: outputs read, token free. The caller releases a request as soon as
     * its outputs are read, in the order requests finish, not after earlier seqs: a backend
     * may need outputs back before it runs an earlier request */
    void (*release_output)(dxs_path_t *p, uint64_t token);
    /* refcount - 1; all tokens of the caller are released */
    void (*close_path)(dxs_path_t *p);
    /* every path closed; waits X at most for live devices, not for hung ones (their
     * resources are leaked); no callback runs or arrives after it returns */
    void (*unload)(dxs_infer_t *h);
} dxs_infer_ops_t;

#ifdef __cplusplus
}
#endif
