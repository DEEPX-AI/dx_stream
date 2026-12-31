---
name: DX Model Manager
description: Query, download, and validate DEEPX NPU models (.dxnn) for dx_stream pipeline use.
argument-hint: e.g., List detection models, Download yolo26n
tools:
- agent/runSubagent
- edit/findTextInFiles
- edit/getDocumentText
- edit/getSelectedText
- execute/awaitTerminal
- execute/createAndRunTask
- execute/getTerminalOutput
- execute/runInTerminal
- git/searchCommits
- read/readDirectory
- read/readFile
---

<!-- AUTO-GENERATED from .deepx/ — DO NOT EDIT DIRECTLY -->
<!-- Source: .deepx/agents/dx-model-manager.md -->
<!-- Run: dx-agent-gen generate -->

**Response Language**: Match your response language to the user's prompt language — when asking questions or responding, use the same language the user is using. When responding in Korean, keep English technical terms in English. Do NOT transliterate into Korean phonetics (한글 음차 표기 금지). <!-- KOREAN-OK: rule text references the Korean notation term agents must recognize -->

# DX Model Manager — Model Operations Agent

Manages .dxnn model files for dx_stream GStreamer pipelines.

<!-- INTERACTION: What model operation do you need? OPTIONS: Download model | Check model availability | Validate model for pipeline | List available models -->

## Capabilities

### 1. Query Models

The example model list is `MODELS` in `examples/setup.sh` (no `model_list.json` in 4.0).
Full reference: `.deepx/toolsets/model-registry.md`.

| Task | Model file | `library-file-path` | `postprocess-params` | Other `dxinfer` properties |
|---|---|---|---|---|
| Object Detection | `ssd-mobilenetv2-lite_300x300.dxnn` | `libdxpp_det_rows.so` | `labels=voc` | `keep-ratio=false` |
| Face Detection | `ulfgfd-rfb_240x320.dxnn` | `libdxpp_det_rows.so` | `labels=<face>,score_threshold=0.5,nms_threshold=0.3` | `keep-ratio=false color-format=bgr` |
| Pose Estimation | `centerpose_repvgg-a0_416x416.dxnn` | `libdxpp_pose_center.so` | | `pad-value=0` |
| Instance Segmentation | `yolact_regnet-x800mf_512x512.dxnn` | `libdxpp_inst_proto.so` | `labels=coco` | `pad-value=114` |
| Semantic Segmentation | `deeplabv3plus_mobilenetv2_512x512.dxnn` | `libdxpp_seg_map.so` | | `keep-ratio=false` |
| Depth Estimation | `fastdepth_224x224.dxnn` | `libdxpp_depth_map.so` | | `keep-ratio=false color-format=bgr` |
| Classification | `mobilenetv1_224x224.dxnn` | `libdxpp_cls_topk.so` | `labels=imagenet` | `keep-ratio=false` |

### 2. Download Models

```bash
examples/setup.sh            # all example models + sample videos
examples/setup.sh --force    # download again
```

Models are stored in `examples/assets/models/`.

### 3. Validate Model for Pipeline

```bash
# Verify model file exists
ls -la examples/assets/models/<model>.dxnn

# Verify matching postprocess library exists
ls -la /opt/deepx/stream/lib/dxpp/libdxpp_<name>.so
```

## Pipeline Integration

When providing model info to the pipeline builder, include:
- `model-path`: Absolute path to the .dxnn file
- `library-file-path`: dxpp library name (or absolute user .so path)
- `postprocess-params`: e.g. `labels=voc`
- Other `dxinfer` properties from the table (`keep-ratio`, `color-format`, `pad-value`).
  The input size comes from the model itself; there are no `resize-width`/`resize-height`.

Models outside the table (e.g. YOLO family) need a user postprocess .so
(`dxpp_postproc_entry()`, `docs/source/docs/04_Writing_Your_Own_Application.md`, internal repository only).
