# dx_stream GStreamer Elements Reference (4.0)

> **Source of truth**: `gst-inspect-1.0 <element>`, `docs/source/docs/Elements/`
> (full property tables, Korean), the user manual `docs/source/docs/Elements/`, and the
> requirements in `req/` (FR/NFR/DEC) (`docs/` and `req/`: internal repository only). If this file disagrees with `gst-inspect-1.0`, the
> installed plugin wins.

DX-STREAM 4.0 ships one plugin (`dxstream`) with 12 elements. Element names are lowercase
(`dxinfer`, not `DxInfer`).

| Element | Role |
|---|---|
| `dxinfer` | Preprocess → inference → postprocess in one element. Attaches results as Meta |
| `dxtracker` | OC-SORT object tracking, adds `track_id` |
| `dxosd` | Draws boxes, labels, keypoints, masks, seg/depth maps, frame class (RGB, BGR, I420, NV12) |
| `dxgather` | Merges the Meta of branches split by `tee` from the same input |
| `dxinputselector` | N:1 — bundles several inputs into one stream; `sink_%u` index becomes `stream_id` |
| `dxoutputselector` | 1:N — splits the bundled stream back into `src_%u` per `stream_id` |
| `dxscale` | Resize (`width`, `height`); format unchanged |
| `dxconvert` | Convert between NV12, I420, RGB, BGR |
| `dxmsgconv` | Meta → JSON (or a user conversion .so) |
| `dxmsgbroker` | Sink: publish messages to MQTT or Kafka |
| `dxvnpudec` | DX-H1 V-NPU H.264/H.265 decoder (only when `libdxvnpu` is installed) |
| `dxvnpuenc` | DX-H1 V-NPU H.264/H.265 encoder (only when `libdxvnpu` is installed) |

**Removed in 4.0** (do not generate): `dxpreprocess`, `dxpostprocess` (merged into
`dxinfer`), `dxrate` (use `videorate max-rate=N drop-only=true`), `dxvnpuoverlay`.
Properties that no longer exist: `preprocess-id`, `secondary-mode`, `function-name`,
`backend` (now `infer-backend`), `dxinputselector max-queue-size`, `dxgather num-sources`,
`config-file-path` on `dxinfer`/`dxtracker`/`dxosd`.

---

## dxinfer

| Property | Default | Notes |
|---|---|---|
| `model-path` | | `.dxnn` file. Required |
| `library-file-path` | | Postprocess .so. A bare file name is looked up in `$DXPP_MODULE_PATH`, else `/opt/deepx/stream/lib/dxpp`. Empty = no postprocess |
| `postprocess-params` | | `key=value,...` passed to the .so, e.g. `score_threshold=0.4,nms_threshold=0.5`, `labels=voc`, `labels=coco`, `labels=imagenet`, `labels=<"a","b">` |
| `infer-backend` | `auto` | `dxrt`, `vnpu`; `auto` tries dxrt then vnpu |
| `device-id` | -1 | -1 = all devices |
| `mode` | `primary` | `secondary` runs once per object found by an upstream `dxinfer` |
| `inference-id` | 0 | Tag for this `dxinfer`'s objects/attributes/tensors. Give each `dxinfer` a different id |
| `target-inference-id`, `target-class-id` | -1 | Secondary: only objects from that `inference-id` / with that label |
| `min-object-width`, `min-object-height` | 0 | Secondary: skip smaller objects |
| `interval` | 0 | Frames skipped between inferences (secondary: per track) |
| `roi` | `-1,-1,-1,-1` | Primary inference area `x1,y1,x2,y2` |
| `keep-ratio`, `pad-value` | true, 0 | Letterbox |
| `color-format` | `rgb` | Model channel order (`rgb`, `bgr`) |
| `input-mean`, `input-std` | 0, 255 | float32 models only: `(pixel - mean) / std` |
| `preprocessor` | `auto` | `auto`, `vnpu`, `rga`, `gles`, `libyuv` |
| `preprocess-library-file-path`, `preprocess-config` | | User preprocess .so |
| `attach-tensors` | false | Copy output tensors into Meta |
| `max-consecutive-failures` | 10 | Below this: WARNING and the frame passes without results |

Postprocess libraries (dx-postprocess, MIT) are per output form, not per model:

| .so | Result | Example model |
|---|---|---|
| `libdxpp_det_rows.so` | Boxes (score threshold, NMS) | ssd-mobilenetv2-lite, ulfgfd (face) |
| `libdxpp_pose_center.so` | Boxes + 17 keypoints | centerpose |
| `libdxpp_inst_proto.so` | Boxes + masks | yolact |
| `libdxpp_seg_map.so` | Class map | deeplabv3plus-mobilenetv2 |
| `libdxpp_depth_map.so` | Depth map | fastdepth |
| `libdxpp_cls_topk.so` | Classification (top-k) | mobilenetv1 |

YOLO-family models have no built-in postprocess yet; use a user .so (see `docs/source/docs/04_Writing_Your_Own_Application.md`, internal repository only).
Per-model settings are in `examples/README.md` and `examples/run_demo.sh`.

```bash
dxinfer model-path=/abs/ssd-mobilenetv2-lite_300x300.dxnn keep-ratio=false \
  library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc
```

## dxtracker

`tracker-name` (OC_SORT), `det-thresh` 0.5, `min-hits` 3, `max-age` 30, `iou-threshold` 0.3,
`asso-func` iou|giou, `delta-t` 3, `inertia` 0.2, `use-byte` false. Place after a `dxinfer`
that produces boxes. Re-attaching an input on the same `dxinputselector` pad resets that
stream's tracks (track_id restarts from 1).

## dxosd, dxscale, dxconvert, dxgather

- `dxosd`: no properties; draws whatever Meta is attached. Needs RGB/BGR/I420/NV12.
- `dxscale width= height=`: 0 = follow downstream caps; one value keeps aspect ratio.
- `dxconvert`: format change only; set the target with a caps filter.
- `dxgather`: request pads `sink_%u`; merges Meta of buffers with the same PTS onto `sink_0`.

## dxinputselector, dxoutputselector

- `dxinputselector latency` (ns, default 0). For file inputs that need PTS order across
  streams set `latency=10000000` (10 ms). `drop-pipeline-eos=true` keeps the pipeline alive
  when all inputs reach EOS (for re-attaching inputs). Sink pad property `source-id` names
  the input (message `sourceId`, Kafka key).
- Put a `queue` after every `dxoutputselector` `src_%u`.
- Do not place `dxscale`/`dxconvert` between the two selectors; put them before
  `dxinputselector` or after `dxoutputselector`.
- Limit frame rate per input with `videorate max-rate=N drop-only=true` before `dxinputselector`.

## dxmsgconv, dxmsgbroker

- `dxmsgconv`: `message-interval` (1), `include-frame` (base64 JPEG),
  `library-file-path` + `config-file-path` for a user conversion .so.
- `dxmsgbroker`: `broker-name` (`mqtt`/`kafka`), `conn-info` (`host:port`, required),
  `topic` (required), `config` (broker cfg, deb: `/etc/dxstream/broker_{mqtt,kafka}.cfg`).
- Connection loss only warns; messages queue up to 50 MB and new ones are dropped on overflow.
- `captureTime` in messages needs GStreamer 1.22+ and `rtspsrc add-reference-timestamp-meta=true`.

```bash
... ! dxinfer ... ! dxtracker ! dxmsgconv ! dxmsgbroker broker-name=mqtt conn-info=localhost:1883 topic=dxs
```

## dxvnpudec, dxvnpuenc (DX-H1 V-NPU, optional)

Present only when `libdxvnpu` is installed (meson option `-Dvnpu=auto|enabled`). Check with
`gst-inspect-1.0 dxvnpudec`.

- `dxvnpudec device-id=-1`: H.264/H.265 → NV12. With a device present, `decodebin` picks it first.
- `dxvnpuenc codec=h264|h265 bitrate=<kbps> device-id=-1`: NV12 → H.264/H.265.
- Zero-copy: `dxvnpudec ! dxinfer infer-backend=vnpu` (primary, no `roi`, model width a multiple of 64).

```bash
filesrc location=a.mp4 ! qtdemux ! h264parse ! dxvnpudec ! \
  dxinfer model-path=/abs/yolact_regnet-x800mf_512x512.dxnn infer-backend=vnpu library-file-path=libdxpp_inst_proto.so ! fakesink
```

---

## Element Ordering Rules

### Valid chains

```
source → decode → dxinfer → dxosd → videoconvert → sink
source → decode → dxinfer → dxtracker → dxosd → sink
source → decode → dxinfer(inference-id=1) → dxtracker → dxinfer(mode=secondary, target-inference-id=1) → dxosd → sink
inputs → dxinputselector → dxinfer → dxtracker → dxoutputselector → queue → per-stream sinks
... → dxinfer → dxmsgconv → dxmsgbroker
```

### Invalid

```
dxtracker before any dxinfer      # no objects to track
dxinfer → dxmsgbroker              # dxmsgbroker needs dxmsgconv output
dxinputselector → dxscale → ...   # do not transform between the selectors
dxpreprocess / dxpostprocess / dxrate   # removed in 4.0
```
