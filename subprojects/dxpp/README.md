<!-- SPDX-License-Identifier: MIT -->
# dx-postprocess (dxpp)

Postprocess C ABI and the DEEPX postprocess libraries. Everything here is MIT (`LICENSE`).
Where each algorithm comes from: `PROVENANCE.md`.

Imported from dx_postprocess 6fac78cf; developed inside dx_stream for now, to be split back out to dx-postprocess later.

DX-Stream does not link any dxpp code. `dxinfer` includes the two headers and loads one
`.so` per stream with `dlopen`.

## Postprocess libraries

One `.so` per output form. Each exports only `dxpp_postproc_entry`. Installed to
`<libdir>/dxpp/` (DX-Stream deb: `/opt/deepx/stream/lib/dxpp/`).

| Library | Model outputs | Result | Params (default) |
|---|---|---|---|
| `libdxpp_cls_topk.so` | F32 scores `[1,C]` (softmax applied if needed) | classification | `top_k` 5, `labels` |
| `libdxpp_depth_map.so` | F32 `[1,1,H,W]` | DEPTH map | — |
| `libdxpp_seg_map.so` | U8/U16 class ids `[1,H,W]` | SEG map | — |
| `libdxpp_det_rows.so` | scores `[1,N,C]` (col 0 = background) + corner boxes `[1,N,4]` in 0..1 | objects | `score_threshold` .3, `nms_threshold` .45, `max_det` 100, `labels` |
| `libdxpp_pose_center.so` | F32 NCHW hm[1], wh[2], hps[2K], reg[2], hm_hp[K], hp_offset[2] | objects + K keypoints | `score_threshold` .3, `nms_threshold` .5, `top_k` 100 |
| `libdxpp_inst_proto.so` | F32 loc `[1,N,4]`, conf `[1,N,C]`, coef `[1,N,P]`, proto `[1,H,W,P]` | objects + masks | `score_threshold` .3, `nms_threshold` .5, `max_det` 100, `labels` |

- `labels`: `voc`, `coco`, `imagenet` (ImageNet-1k, 1000 WordNet names, e.g. 0 = `tench`) or a list of names. The count must match the model's classes.
- Unknown params and wrong output shapes fail at create with a message naming the library.
- Leading axes of size 1 are accepted, e.g. `[1,1,N,4]` for `[1,N,4]`.

Models checked against these libraries: DX-Stream `examples/README.md`.

```sh
gst-launch-1.0 ... ! dxinfer model-path=ssd-mobilenetv2-lite_300x300.dxnn \
    library-file-path=libdxpp_det_rows.so postprocess-params="labels=voc" ! dxosd ! ...
```

A bare file name is looked up in the dxpp dir (`DXPP_MODULE_PATH` overrides it); a path is
used as is.

## Your own postprocess

- Headers: `dxpp/dxpp_types.h`, `dxpp/dxpp_postproc.h` (C, `stdint.h` only).
- Export exactly one symbol: `const dxpp_postproc_t *dxpp_postproc_entry(void)`.
- `create(m, config_json, &ctx)`: `config_json` is a JSON object string, `"{}"` when no
  params. Tensors in `m->outputs` have `data == NULL`. On failure `*ctx` may be set so
  `last_error(ctx)` can say why; the host then destroys it.
- `process(ctx, in, n, &out)`: `*out` and everything it points to stay valid until the next
  `process` or `destroy` on the same ctx. One ctx is never called from two threads at once.
  Nonzero drops that frame's result only.
- Coordinates are in model input pixels (`m->in_w` x `m->in_h`). The host maps them to the
  frame.
- Set every `struct_size` to `sizeof` (table, result, each object). The host accepts any
  size from the 4.0.0 layout up to its own, reads only what it covers and walks `objects`
  with the stride `objects[0].struct_size`, so a 4.0 `.so` keeps working on later 4.x hosts.
  A `.so` built against another major version is rejected and must be rebuilt (ABI contract
  in `dxpp_types.h`).
- `extra_type`/`extra_size`/`extra` on the result and each object: your own opaque data
  (0/NULL = none). DX-Stream copies `extra_size` bytes into user meta of type `extra_type`
  on the frame (primary) or target object (secondary), or on the object created from it.
  Nothing is attached when `extra_type` or `extra_size` is 0; `extra_size > 0` with
  `extra == NULL` drops the whole result. Readers get only the data pointer, not the size, so
  `extra_type` must identify a fixed layout (or the data must carry its own length).
- `dxpp_map_view_t.stride` is in bytes. SEG and MASK are `uint8_t`, DEPTH is `float`. MASK
  values are 0 or 255.
- PPU tensors (`DXPP_DTYPE_BBOX/FACE/POSE`) have `dims = {1, count}`; records are
  `dxpp_ppu_*_t`. No library here decodes them.
- Example: `examples/custom_postprocess/custom_postprocess.c`. Libraries without
  `dxpp_postproc_entry` (e.g. DX-Stream v1 libraries) fail to load with a rebuild message.

## Build

```sh
meson setup build -Dtests=true
meson compile -C build && meson test -C build
meson install -C build
```

Installed: `include/dxpp/{dxpp_types.h,dxpp_postproc.h}`, `dxpp.pc`,
`<libdir>/dxpp/libdxpp_*.so`, `share/licenses/dxpp/LICENSE`.

As a meson subproject: `dxpp_dep` (headers), `dxpp_form_modules`, `dxpp_forms_dir`.
