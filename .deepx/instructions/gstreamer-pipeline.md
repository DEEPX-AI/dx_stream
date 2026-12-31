# GStreamer Pipeline Composition Guide (dx_stream 4.0)

Element properties: [dx-stream-elements.md](../toolsets/dx-stream-elements.md),
`docs/source/docs/Elements/` (internal repository only), `gst-inspect-1.0 <element>`. Working demos: `examples/run_demo.sh --print`
prints the exact pipeline for each demo (det, face, pose, inst, seg, depth, cls, multi, RTSP).

## Pipeline Patterns

### Pattern 1: Single Network

```bash
gst-launch-1.0 filesrc location=/abs/video.mp4 ! decodebin ! \
    dxinfer model-path=/abs/ssd-mobilenetv2-lite_300x300.dxnn keep-ratio=false \
        library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    dxosd ! videoconvert ! fpsdisplaysink sync=false
```

### Pattern 2: Tracking

```bash
gst-launch-1.0 filesrc location=/abs/video.mp4 ! decodebin ! \
    dxinfer model-path=/abs/ssd-mobilenetv2-lite_300x300.dxnn keep-ratio=false \
        library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    dxtracker ! dxosd ! videoconvert ! fpsdisplaysink sync=false
```

### Pattern 3: Multi-Stream (shared inference)

```bash
gst-launch-1.0 -e \
    dxinputselector name=in ! \
        dxinfer model-path=/abs/ssd-mobilenetv2-lite_300x300.dxnn keep-ratio=false \
            library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
        dxtracker ! dxosd ! dxoutputselector name=out \
    filesrc location=/abs/a.mp4 ! decodebin ! videorate max-rate=15 drop-only=true ! in.sink_0 \
    filesrc location=/abs/b.mp4 ! decodebin ! videorate max-rate=15 drop-only=true ! in.sink_1 \
    out.src_0 ! queue ! dxscale width=640 height=360 ! videoconvert ! comp.sink_0 \
    out.src_1 ! queue ! dxscale width=640 height=360 ! videoconvert ! comp.sink_1 \
    compositor name=comp sink_1::xpos=640 ! videoconvert ! fpsdisplaysink sync=false
```

- RTSP inputs: replace `filesrc ... ! decodebin` with
  `rtspsrc location=rtsp://cam1 ! decodebin` (or `uridecodebin uri=rtsp://...`).
- Known issue: lowering the frame rate with `videorate` **after** `compositor` on
  `dxoutputselector` outputs stalls the pipeline; limit the rate before `dxinputselector`.

### Pattern 4: Secondary Inference

```bash
gst-launch-1.0 filesrc location=/abs/video.mp4 ! decodebin ! \
    dxinfer model-path=/abs/DET.dxnn library-file-path=libdxpp_det_rows.so inference-id=1 ! \
    dxtracker ! tee name=t \
    t. ! queue ! dxinfer mode=secondary model-path=/abs/CLS.dxnn library-file-path=libdxpp_cls_topk.so \
        inference-id=2 target-inference-id=1 ! g.sink_0 \
    t. ! queue ! dxinfer mode=secondary model-path=/abs/FACE.dxnn library-file-path=libdxpp_det_rows.so \
        inference-id=3 target-inference-id=1 target-class-id=0 min-object-width=50 min-object-height=50 interval=5 ! g.sink_1 \
    dxgather name=g ! dxosd ! videoconvert ! fpsdisplaysink sync=false
```

A single secondary model needs no `tee`/`dxgather`: chain it directly after `dxtracker`.

### Pattern 5: Broker (MQTT/Kafka)

```bash
gst-launch-1.0 -e filesrc location=/abs/video.mp4 ! decodebin ! \
    dxinfer model-path=/abs/ssd-mobilenetv2-lite_300x300.dxnn keep-ratio=false \
        library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    dxtracker ! dxmsgconv ! \
    dxmsgbroker broker-name=mqtt conn-info=localhost:1883 topic=detections
# Kafka: broker-name=kafka conn-info=localhost:9092 config=/etc/dxstream/broker_kafka.cfg
```

### Pattern 6: DX-H1 V-NPU (optional, zero-copy)

```bash
gst-launch-1.0 filesrc location=/abs/video.mp4 ! qtdemux ! h264parse ! dxvnpudec ! \
    dxinfer model-path=/abs/yolact_regnet-x800mf_512x512.dxnn infer-backend=vnpu \
        library-file-path=libdxpp_inst_proto.so ! \
    dxosd ! videoconvert ! fpsdisplaysink sync=false
```

Only when `gst-inspect-1.0 dxvnpudec` succeeds. Otherwise use `decodebin`.

---

## Critical Rules

1. **One `dxinfer` per model.** Preprocess and postprocess are properties of `dxinfer`
   (`preprocessor`, `library-file-path`, `postprocess-params`). Never generate `dxpreprocess`,
   `dxpostprocess`, `preprocess-id`, `secondary-mode`, `function-name` or JSON config files.
2. **Distinct `inference-id`** per `dxinfer`; secondary stages select their input objects with
   `target-inference-id` (and optionally `target-class-id`).
3. **Queues**: put a `queue` after each `dxoutputselector` `src_%u` and at the start of each
   `tee` branch. Elsewhere a `queue` only decouples threads.
4. **Frame rate**: `videorate max-rate=N drop-only=true` per input (there is no `dxrate`).
   Without `drop-only=true`, `videorate` duplicates frames.
5. **`dxmsgconv` before `dxmsgbroker`.**
6. **`dxtracker` after a `dxinfer` that produces boxes.**
7. **No transform between the selectors**: `dxscale`/`dxconvert` go before
   `dxinputselector` or after `dxoutputselector`.
8. **`x264enc`** needs `tune=zerolatency` (with `tee` or `dxoutputselector`), plus
   `bitrate=4000 speed-preset=ultrafast` in generated apps.

## Custom postprocess .so

1. Implement the entry `dxpp_postproc_entry` from `dxpp/dxpp_postproc.h` (`docs/source/docs/04_Writing_Your_Own_Application.md`, internal repository only).
2. Build it as a shared library; point `dxinfer library-file-path=` at its absolute path (or
   copy it into `$DXPP_MODULE_PATH`).
3. Pass parameters with `postprocess-params=key=value,...`.

```bash
nm -D /abs/libmy_post.so | grep dxpp_postproc_entry
```
