#pragma once
#include <dxvnpu/dxvnpu_c_api.h>
#include <gst/gst.h>
#include <cstddef>
#include <cstdint>
#include "dxs_infer_ops.h"
#include "dxs_preprocess.h"

/* direct inputs a pipeline hands out before one is put (measured), so the depth of a pipe */
#define VNPU_DEPTH 4u
#define VNPU_SUBMIT_MS 3000
/* devices a loaded model can use */
#define VNPU_MAX_DEV 16u
/* processor (RGA) limits, enforced by libdxvnpu at put or hanging the device */
#define RGA_MIN_W 68u
#define RGA_MAX_IN 8176u
#define RGA_MAX_OUT 8128u
#define RGA_SCALE 8u
#define VNPU_SPEC_MAGIC 0x31505356u /* "VSP1" */

/* DXS_IN_VNPU path spec in dxs_path_spec_t.bytes, written by the preprocessor's create.
 * Zero-filled before use so equal specs are equal bytes. */
struct vnpu_spec_t {
    uint32_t magic;
    uint32_t mem;    /* dxs_mem_t of the frames */
    uint32_t format; /* dxs_pix_t */
    uint32_t width, height;
    int32_t device;
    uint32_t color; /* dxs_color_t */
    uint32_t keep, pad;
    dxs_recti_t crop; /* rect read: even, inside the frame */
    uint32_t nonce;   /* per preprocessor: a path, and its processor, per stream */
};
static_assert(sizeof(vnpu_spec_t) <= DXS_PATH_SPEC_MAX, "vnpu spec does not fit");

/* dxs_in_buf_t.slot of a DXS_IN_VNPU token: the preprocessor's run fills it, submit puts it */
struct vnpu_slot_t {
    const vnpu_spec_t *spec;
    /* host frames: mapped direct input; run writes the packed planes and sets size */
    dxvnpu_buffer_t in;
    void *ptr;
    size_t cap, size;
    /* device frames: the frame, one device reference that a successful submit consumes */
    dxvnpu_buffer_t frame;
};

/* "dxs-vnpu", set up by dxs_module_entry */
GST_DEBUG_CATEGORY_EXTERN(dxs_vnpu_debug);

int vnpu_map_code(dxvnpu_status_t s) noexcept;
int vnpu_fail(char *msg, const char *what, dxvnpu_status_t s) noexcept;
dxvnpu_color_format_t vnpu_format(uint32_t pix) noexcept;
/* devices usable for pipelines */
int vnpu_devices(uint64_t *n, char *msg) noexcept;
/* the processor letterbox: integer scale, even size and offset, centered */
dxs_recti_t vnpu_place(uint32_t mw, uint32_t mh, uint32_t w, uint32_t h, bool keep) noexcept;

extern const dxs_preprocess_ops_t vnpu_pre_ops;
