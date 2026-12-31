---
name: dx-agent-stream-model-management
description: Model management for dx_stream pipelines
---

<!-- AUTO-GENERATED from .deepx/ — DO NOT EDIT DIRECTLY -->
<!-- Source: .deepx/skills/dx-agent-stream-model-management/SKILL.md -->
<!-- Run: dx-agent-gen generate -->

# Skill: dx_stream Model Management

> **This skill document is sufficient.** Read this FIRST before exploring source code.

## Overview

Manage .dxnn model files for dx_stream GStreamer pipelines: list the example models,
download them, and pick the matching `dxinfer` postprocess settings.

## Usage

Invoke with `/dx-agent-stream-model-management` or ask the dx-model-manager agent directly.
Full reference: `.deepx/toolsets/model-registry.md`.

## Example Models (examples/setup.sh)

| Task | Model file | `library-file-path` | `postprocess-params` | Other `dxinfer` properties |
|---|---|---|---|---|
| Object Detection | `ssd-mobilenetv2-lite_300x300.dxnn` | `libdxpp_det_rows.so` | `labels=voc` | `keep-ratio=false` |
| Face Detection | `ulfgfd-rfb_240x320.dxnn` | `libdxpp_det_rows.so` | `labels=<face>,score_threshold=0.5,nms_threshold=0.3` | `keep-ratio=false color-format=bgr` |
| Pose Estimation | `centerpose_repvgg-a0_416x416.dxnn` | `libdxpp_pose_center.so` | | `pad-value=0` |
| Instance Segmentation | `yolact_regnet-x800mf_512x512.dxnn` | `libdxpp_inst_proto.so` | `labels=coco` | `pad-value=114` |
| Semantic Segmentation | `deeplabv3plus_mobilenetv2_512x512.dxnn` | `libdxpp_seg_map.so` | | `keep-ratio=false` |
| Depth Estimation | `fastdepth_224x224.dxnn` | `libdxpp_depth_map.so` | | `keep-ratio=false color-format=bgr` |
| Classification | `mobilenetv1_224x224.dxnn` | `libdxpp_cls_topk.so` | `labels=imagenet` | `keep-ratio=false` |

There is no `model_list.json` in 4.0; the model list is `MODELS` in `examples/setup.sh`.
Other models (e.g. YOLO family) need a user postprocess .so (`dxpp_postproc_entry()`,
see `docs/source/docs/04_Writing_Your_Own_Application.md`, internal repository only).

## Download Models

```bash
examples/setup.sh            # all example models + sample videos
examples/setup.sh --force    # download again
# Models are stored at examples/assets/models/<model>.dxnn
```

## Validate .dxnn for Pipeline Use

```bash
# 1. Check model file exists
ls -la examples/assets/models/ssd-mobilenetv2-lite_300x300.dxnn

# 2. Check matching postprocess library
ls -la /opt/deepx/stream/lib/dxpp/libdxpp_det_rows.so

# 3. Test with a minimal pipeline
gst-launch-1.0 videotestsrc num-buffers=10 ! video/x-raw,width=640,height=480 ! \
    dxinfer model-path=$(pwd)/examples/assets/models/ssd-mobilenetv2-lite_300x300.dxnn \
        keep-ratio=false library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    fakesink sync=false
```
