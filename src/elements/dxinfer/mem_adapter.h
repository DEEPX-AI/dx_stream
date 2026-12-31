#pragma once
#include <functional>
#include <vector>
#include <gst/gst.h>
#include <gst/video/video.h>
#include "dxs_preprocess.h"
#include "dxs_vnpu_memory.h"

#define TILED_HINT "put \"videoconvert ! video/x-raw,format=NV12\" before dxinfer"

/* GstBuffer / caps -> dxs_src_frame_t. Caps say what may come (B); the memory kind of each
 * buffer is decided from the buffer itself (C, D). */

/* Fixed caps of a stream */
struct mem_caps_t {
    GstVideoInfo info{}; /* plain format: DMA_DRM resolved, NV12_128C8 as NV12 */
    uint32_t pix = 0;    /* dxs_pix_t */
    uint32_t mem = 0;    /* dxs_mem_t announced by the caps */
    uint64_t modifier = 0;
    bool sand = false; /* NV12_128C8 */
};

/* Common FOURCC[:modifier] parsing for inference and video negotiation. */
bool mem_pix_from_drm(const char *s, uint32_t *pix, uint64_t *mod);

/* FALSE: format not importable, msg says why */
bool mem_caps_parse(const GstCaps *caps, mem_caps_t *mc, char msg[DXS_MSG_LEN]);

/* memory:DMABuf or NV12_128C8 caps (frames only a DMABUF reader takes) */
bool mem_caps_is_dmabuf(const GstCaps *caps);

/* DRM_FORMAT_MOD_BROADCOM_SAND128 (any column height): the CPU detiles it */
bool mem_is_sand(uint64_t modifier);

/* B: keeps the structures (and format values) of caps for which accept(caps-only frame) holds;
 * DMABuf structures first. Non video/x-raw structures stay. Returns new caps. */
GstCaps *mem_caps_filter(const GstCaps *caps,
                         const std::function<bool(const dxs_src_frame_t &)> &accept);

/* One imported buffer; valid until mem_frame_release */
struct mem_frame_t {
    dxs_src_frame_t f{};
    GstVideoFrame vf{};
    bool mapped = false;
    DxsVnpuMemory *vnpu = nullptr;
    uint64_t buf_offset[DXS_MAX_PLANES] = {}; /* plane offset in the buffer */
    std::vector<uint8_t> detiled;              /* SAND frame copied linear for the CPU */
};

/* FALSE with msg when the buffer cannot be read */
bool mem_frame_import(GstBuffer *buf, const mem_caps_t *mc, mem_frame_t *m,
                      char msg[DXS_MSG_LEN]);
void mem_frame_release(mem_frame_t *m);

/* Layout that a preprocessor set up in C depends on */
struct mem_key_t {
    uint32_t format = 0, width = 0, height = 0, mem = 0, n_planes = 0;
    uint32_t stride[DXS_MAX_PLANES] = {};
    uint64_t buf_offset[DXS_MAX_PLANES] = {};
    uint32_t has_fd = 0, slice_height = 0;
    int32_t device = -1;
    uint64_t modifier = 0;
    bool operator==(const mem_key_t &o) const;
    bool operator!=(const mem_key_t &o) const { return !(*this == o); }
};

mem_key_t mem_key(const mem_frame_t *m);

const char *mem_name(uint32_t mem);
const char *mem_pix_name(uint32_t pix);
