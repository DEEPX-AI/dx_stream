# Model Registry Reference

> **Source of truth**: `examples/setup.sh` (model list) and `examples/run_demo.sh`
> (`--print` shows the exact `dxinfer` properties per model).

## Overview

DX-Stream 4.0 has no `model_list.json` registry. `examples/setup.sh` downloads the
example models (`MODEL_URL` in the script) into `examples/assets/models/` and the sample
videos into `examples/assets/videos/`. `examples/setup.sh --force` downloads again.

## Example Models (7)

| Task | Model file | `library-file-path` | `postprocess-params` | Other `dxinfer` properties |
|---|---|---|---|---|
| Object Detection | `ssd-mobilenetv2-lite_300x300.dxnn` | `libdxpp_det_rows.so` | `labels=voc` | `keep-ratio=false` |
| Face Detection | `ulfgfd-rfb_240x320.dxnn` | `libdxpp_det_rows.so` | `labels=<face>,score_threshold=0.5,nms_threshold=0.3` | `keep-ratio=false color-format=bgr` |
| Pose Estimation | `centerpose_repvgg-a0_416x416.dxnn` | `libdxpp_pose_center.so` | | `pad-value=0` |
| Instance Segmentation | `yolact_regnet-x800mf_512x512.dxnn` | `libdxpp_inst_proto.so` | `labels=coco` | `pad-value=114` |
| Semantic Segmentation | `deeplabv3plus_mobilenetv2_512x512.dxnn` | `libdxpp_seg_map.so` | | `keep-ratio=false` |
| Depth Estimation | `fastdepth_224x224.dxnn` | `libdxpp_depth_map.so` | | `keep-ratio=false color-format=bgr` |
| Classification | `mobilenetv1_224x224.dxnn` | `libdxpp_cls_topk.so` | `labels=imagenet` | `keep-ratio=false` |

## dxpp Libraries

Installed in `/opt/deepx/stream/lib/dxpp/` (build tree: `build/subprojects/dxpp/src`,
`DXPP_MODULE_PATH`). `library-file-path` takes the bare name or an absolute path.

| Library | Output form |
|---|---|
| `libdxpp_det_rows.so` | Detection rows (box, score, label) |
| `libdxpp_pose_center.so` | CenterPose keypoints |
| `libdxpp_inst_proto.so` | Instance masks (prototype + coefficients) |
| `libdxpp_seg_map.so` | Semantic segmentation map |
| `libdxpp_depth_map.so` | Depth map |
| `libdxpp_cls_topk.so` | Classification top-k |

Models outside this list (e.g. YOLO family) have no built-in postprocess in 4.0: write a
user .so with `dxpp_postproc_entry()` (`dxpp/dxpp_postproc.h`, see `docs/source/docs/04_Writing_Your_Own_Application.md`, internal repository only).

## Query Pattern

```python
POSTPROCESS_MAP = {
    'ssd-mobilenetv2-lite_300x300': 'libdxpp_det_rows.so',
    'ulfgfd-rfb_240x320': 'libdxpp_det_rows.so',
    'centerpose_repvgg-a0_416x416': 'libdxpp_pose_center.so',
    'yolact_regnet-x800mf_512x512': 'libdxpp_inst_proto.so',
    'deeplabv3plus_mobilenetv2_512x512': 'libdxpp_seg_map.so',
    'fastdepth_224x224': 'libdxpp_depth_map.so',
    'mobilenetv1_224x224': 'libdxpp_cls_topk.so',
}

def get_postprocess_lib(model_name):
    """Return the dxpp library name for an example model, or None."""
    return POSTPROCESS_MAP.get(model_name.replace('.dxnn', ''))
```

## Download

```bash
examples/setup.sh           # all example models + videos (videos about 1.1 GB)
ls examples/assets/models/
```

## Compatibility

- Models must be compiled for DX-RT v2 (`dxrt-v2`). A missing runtime is reported by
  `dxinfer` as "DX-RT v2 is not installed".
- On DX-H1 with `infer-backend=vnpu`, the same `.dxnn` runs on the V-NPU.
