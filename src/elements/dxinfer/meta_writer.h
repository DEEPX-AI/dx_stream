#pragma once
#include <dxpp/dxpp_postproc.h>
#include <dxstream/dxs_frame.h>
#include <dxstream/dxs_object.h>
#include "dxs_transform.h"

enum {
    PP_WARN_MAPS_IGNORED = 1 << 1,
    PP_WARN_FRAME_MASK = 1 << 2,
    PP_WARN_FRAME_FEATURE = 1 << 3,
    PP_WARN_META_FAILED = 1 << 4,
    PP_WARN_DUP_ID = 1 << 5,
};

/* Writes r into frame (primary, obj == NULL) or for the target obj (secondary): objects become
 * new frame objects, classifications attributes of the frame or obj (obj's label is kept), the
 * result extra user meta of the frame or obj. PP_WARN_DUP_ID: the frame or obj already had
 * attributes of inference_id. pl maps model input pixels back to the frame; NULL means identity. */
unsigned pp_write(const dxpp_result_view_t *r, const dxs_placement_t *pl, uint32_t in_w,
                  uint32_t in_h, uint32_t inference_id, dxs_frame_t *frame, dxs_object_t *obj);
