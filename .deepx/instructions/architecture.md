# dx_stream 4.0 Architecture

## Overview

dx_stream is a GStreamer-based video analytics framework for DEEPX NPUs (DX-M1 via DX-RT,
DX-H1 V-NPU via libdxvnpu). One plugin (`dxstream`) registers all elements. `dxinfer` does
preprocess, inference and postprocess in one element; tracking, drawing, multi-stream routing
and message brokering are separate elements.
See the [element reference](../toolsets/dx-stream-elements.md) and `docs/source/docs/Elements/` (internal repository only).

Source of truth, in order: the code, `req/` (FR/NFR/DEC requirements, `req/README.md`; internal repository only),
`docs/source/docs/04_Writing_Your_Own_Application.md`, `docs/source/docs/Elements/`, `docs/source/docs/02_DX-STREAM_Installation.md`, the user manual in
`docs/source/docs/` (internal repository only). Agent docs in `.deepx/` summarize these and may lag behind.

## Source layout

```
dx_stream/
  meson.build, meson_options.txt   # options: dxrt, vnpu, gles, rga (auto/enabled/disabled), tests
  src/core/        # plugin entry (gstdxstream.cpp), preprocess (libyuv, custom), module loader
  src/elements/    # dxinfer, dxtracker, dxosd, dxgather, dxinputselector, dxoutputselector,
                   # dxscale, dxconvert, dxmsgconv, dxmsgbroker, dxvnpudec, dxvnpuenc
  src/meta/        # libdxstream.so.4: frame/object/tensor meta, C API
  src/modules/     # runtime-loaded backends: dxrt, vnpu, rga, gles, mqtt, kafka (libdxs-*.so)
  include/dxstream # public headers (dxs_c_api.h, dxs_preproc.h, dxs_msgconv.h)
  subprojects/dxpp # dx-postprocess (MIT): libdxpp_<form>.so postprocess libraries
  subprojects/libyuv
  python/          # pydxstream (ctypes wrapper of libdxstream.so.4)
  examples/        # run_demo.sh (demo menu), setup.sh (models + videos), README.md
  configs/         # broker_mqtt.cfg, broker_kafka.cfg
  scripts/         # install_build_deps.sh, install_runtime_deps.sh, build.sh (+ .ps1 for Windows)
  debian/          # deb packaging (profile pkg.dxstream.novnpu builds without V-NPU; internal repository only)
  req/             # requirements (FR/NFR/DEC) and dashboard (internal repository only)
  docs/            # API.md, ELEMENTS.md, BUILD.md, INSTALL.md, user manual (mkdocs) (internal repository only)
```

Installed layout (deb): prefix `/opt/deepx/stream` (`lib/libdxstream.so.4`, `lib/dxpp`,
`lib/modules`, `include`), the plugin in the system GStreamer plugin directory, broker configs
in `/etc/dxstream`. No `GST_PLUGIN_PATH` or `.bashrc` edit is needed. Source installs: see
`docs/source/docs/02_DX-STREAM_Installation.md` (internal repository only).

## Element categories

| Category | Elements |
|---|---|
| Inference | `dxinfer` (preprocess + inference + postprocess) |
| Analysis | `dxtracker` (OC-SORT) |
| Display | `dxosd` |
| Routing | `dxinputselector`, `dxoutputselector`, `dxgather` |
| Transform | `dxscale`, `dxconvert` |
| Messaging | `dxmsgconv`, `dxmsgbroker` |
| V-NPU codec (optional) | `dxvnpudec`, `dxvnpuenc` |

Removed in 4.0: `dxpreprocess`, `dxpostprocess`, `dxrate`, `dxvnpuoverlay`.

## Backends and accelerators

- Inference: `dxinfer infer-backend=auto|dxrt|vnpu`. `auto` tries DX-RT, then V-NPU.
- Preprocess: `dxinfer preprocessor=auto|vnpu|rga|gles|libyuv`; libyuv (CPU) is always present.
- V-NPU (DX-H1) is optional. Without `libdxvnpu`, `dxvnpudec`/`dxvnpuenc` are absent and
  pipelines must use software codecs. `dxvnpudec ! dxinfer infer-backend=vnpu` is zero-copy.

## Postprocess libraries (dxpp)

Postprocess is per output form, not per model: `libdxpp_det_rows.so`, `libdxpp_pose_center.so`,
`libdxpp_inst_proto.so`, `libdxpp_seg_map.so`, `libdxpp_depth_map.so`, `libdxpp_cls_topk.so`.
`dxinfer library-file-path=<name>.so` finds them in `$DXPP_MODULE_PATH` or
`/opt/deepx/stream/lib/dxpp`; parameters go in `postprocess-params` (no JSON config files).
User postprocess libraries use `dxpp/dxpp_postproc.h` (`docs/source/docs/04_Writing_Your_Own_Application.md`, internal repository only). YOLO-family models
need a user .so for now.

## Metadata

`dxinfer` attaches a frame meta (`dxs_frame_t`) with objects (`dxs_object_t`). Read and edit it
from C (`<dxstream/dxs_c_api.h>`) or Python (`pydxstream`). See
[dx-stream-metadata.md](../toolsets/dx-stream-metadata.md).

## Message broker

`... ! dxmsgconv ! dxmsgbroker broker-name=mqtt|kafka conn-info=host:port topic=<t>`.
MQTT uses libmosquitto, Kafka uses librdkafka, both loaded as modules. `dxmsgconv` emits the
4.0 JSON format (`streamId`, `seqId`, `objects[]`, optional `sourceId`, `captureTime`).

## Build

See `docs/source/docs/02_DX-STREAM_Installation.md` (internal repository only): `scripts/install_build_deps.sh`, then `scripts/build.sh`
(`--debug --clean --test --build-tests --prefix --install --uninstall -D<meson option>`).
Windows: `scripts/build.ps1` (see `docs/source/docs/Appendix_Build_on_Windows.md`, internal repository only).
