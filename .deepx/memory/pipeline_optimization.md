# Pipeline Optimization — dx_stream

Performance tuning patterns for dx_stream GStreamer pipelines.

---

## Queue Sizing

Queue elements control buffering between pipeline stages. Sizing affects
latency vs. throughput trade-off.

| Use Case | Recommended `max-size-buffers` | Rationale |
|---|---|---|
| Single network (low latency) | 1 | Minimize buffering, process latest frame |
| Multi-stream (throughput) | 10 | Allow buffering to smooth frame scheduling |
| RTSP (variable rate) | 2 | Small buffer to absorb rate variation |
| Secondary mode | 1 | Prevent stale ROI accumulation |

```bash
# Low-latency single stream
queue max-size-buffers=1

# High-throughput multi-stream
queue max-size-buffers=10 max-size-bytes=0 max-size-time=0
```

---

## Frame Rate Control (`videorate`)

`dxrate` was removed in 4.0. Limit a fast source with `videorate` in drop-only mode
(plain `videorate` duplicates frames to fill the rate):

```bash
# Limit to 15 FPS for power efficiency
... ! decodebin ! videorate max-rate=15 drop-only=true ! ...
```

To skip inference without dropping frames, use `dxinfer interval=N` instead.

**Tuning:** Set `max-rate` to match or slightly exceed the NPU's processing
throughput. Too low wastes NPU capacity; too high overwhelms the pipeline.

---

## Multi-Stream Balancing

For multi-stream pipelines, balance the load across streams:

1. **Compositor grid**: Use DxScale to resize each stream to grid cell dimensions
   before compositing. Avoid scaling in the compositor itself.

2. **Input/Output Selector**: DxInputSelector round-robins through N streams.
   Effective throughput per stream = total_fps / N.
   For 4 streams at 30 FPS total: each stream gets ~7.5 FPS.

3. **Independent pipelines**: Each stream has its own inference chain.
   Better per-stream FPS but higher NPU contention.

```bash
# Selector approach (shared inference, N streams)
# Total FPS ÷ N = per-stream FPS
dxinputselector name=in ! dxinfer ! dxoutputselector name=out  (out.src_N ! queue ! dxosd ! ...)

# Independent approach (per-stream inference)
# Each stream gets full inference FPS, but NPU contention
stream1: source ! decodebin ! dxinfer ! dxosd ! sink
stream2: source ! decodebin ! dxinfer ! dxosd ! sink
```

---

## Tracker Overhead

DxTracker adds per-frame computation for multi-object tracking:

- **OC-SORT** overhead: ~1-3ms per frame depending on object count
- Tracker runs on CPU, not NPU
- High object counts (>50) may cause visible FPS impact

**Optimization:**
- Set `dxtracker max-age=N` to limit track retention
- Raise `dxtracker det-thresh` to ignore low-score detections
- Use `min-object-width`/`min-object-height` on a secondary `dxinfer` to skip small objects
- Increase `dxtracker min-hits` to filter unstable tracks

---

## DxConvert Placement

DxConvert handles color space conversion. Placement matters for performance:

```bash
# GOOD: Convert once before display
... ! dxosd ! dxconvert ! video/x-raw,format=I420 ! sink

# BAD: Convert in front of dxinfer (unnecessary overhead)
... ! decodebin ! dxconvert ! dxinfer ! ...
```

`dxinfer` converts color internally for NPU input (`color-format=rgb|bgr`).
Only use DxConvert for display format requirements.

---

## GST_TRACERS Profiling

Use GStreamer tracers to identify bottlenecks:

```bash
# Frame rate per element
GST_TRACERS="framerate" GST_DEBUG=GST_TRACER:7 gst-launch-1.0 ...

# Per-element processing time (requires GstShark)
GST_TRACERS="proctime" GST_DEBUG=GST_TRACER:7 gst-launch-1.0 ...

# Inter-element latency
GST_TRACERS="interlatency" GST_DEBUG=GST_TRACER:7 gst-launch-1.0 ...

# Combined analysis
GST_TRACERS="framerate;interlatency;proctime" GST_DEBUG=GST_TRACER:7 gst-launch-1.0 ...
```

Interpret results:
- **framerate** shows FPS at each element's src pad
- **proctime** shows time spent in each element's chain/event function
- **interlatency** shows time between elements

Bottleneck is the element with lowest FPS or highest proctime.

---

## Skipping Frames (`interval`)

`dxinfer` has no `batch-size`. To lower NPU load, skip inference on some frames:

```bash
dxinfer ... interval=2        # infer 1 of every 3 frames; others pass without results
```

With a tracker, boxes stay on screen between inferred frames only for tracked
objects (`max-age` counts inferred frames). A secondary `dxinfer` counts `interval` per track.

---

## Zero-Copy Buffer Optimization

dx_stream elements support zero-copy buffer passing where possible:
- Decoder → DxInfer: no copy; preprocessing writes straight into the NPU input buffer
- dxvnpudec → dxinfer (DX-H1): DMA-BUF zero-copy (`docs/source/docs/Elements/`, internal repository only)
- Between queue elements: Always zero-copy (GstBuffer refcounting)
- DxOsd rendering: In-place modification when possible

To maximize zero-copy:
- Avoid unnecessary videoconvert elements in the inference chain
- Use DxConvert only at the final display stage
- Keep consistent color format through the pipeline

---

## Pipeline Latency Budget

Typical latency breakdown for a single-network pipeline:

| Stage | Typical Latency | Notes |
|---|---|---|
| Source decode | 5-15ms | Depends on codec (H.264 < H.265) |
| Queue | <1ms | Buffer passing |
| DxInfer | 10-30ms | Preprocess + NPU + dxpp postprocess (CPU) |
| DxTracker | 1-3ms | OC-SORT on CPU |
| DxOsd | 1-2ms | Drawing overlays |
| Display | 2-5ms | Video sink rendering |
| **Total** | **~20-60ms** | **16-50 FPS** |

Primary bottleneck is usually DxInfer (NPU inference time).
