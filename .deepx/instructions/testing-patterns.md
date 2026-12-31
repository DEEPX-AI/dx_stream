# dx_stream Testing Patterns

## Pipeline Validation

### GStreamer Debug Levels

Set `GST_DEBUG` to control verbosity:

```bash
# Level 0: No output
# Level 1: ERROR only
# Level 2: WARNING + ERROR
# Level 3: FIXME + WARNING + ERROR
# Level 4: INFO + all above
# Level 5: DEBUG + all above
# Level 6: LOG + all above (very verbose)
# Level 7: TRACE (extremely verbose)

# Global debug level
GST_DEBUG=3 gst-launch-1.0 ...

# Per-element debug
GST_DEBUG=dxinfer:5,dxtracker:4 gst-launch-1.0 ...

# Log to file
GST_DEBUG=4 GST_DEBUG_FILE=/tmp/gst-debug.log gst-launch-1.0 ...
```

### Pipeline Parse Test

Validate pipeline syntax without running:

```bash
# Parse-only validation (checks element existence and link compatibility)
gst-launch-1.0 --gst-print-args <pipeline_string> 2>&1

# Verify specific element is registered
gst-inspect-1.0 dxinfer
gst-inspect-1.0 dxtracker
```

### Element Registration Check

```bash
# List all dx_stream elements
gst-inspect-1.0 | grep dx

# Expected output (order may differ; dxvnpudec/dxvnpuenc only with libdxvnpu):
# dxstream:  dxinfer: DXInfer
# dxstream:  dxtracker: DXTracker
# dxstream:  dxosd: DXOsd
# dxstream:  dxgather: DxGather
# dxstream:  dxinputselector: DXInputSelector
# dxstream:  dxoutputselector: DXOutputSelector
# dxstream:  dxmsgconv: DXMsgConv
# dxstream:  dxmsgbroker: DXMsgBroker
# dxstream:  dxscale: DXScale
# dxstream:  dxconvert: DXConvert
# dxstream:  dxvnpudec: DEEPX vnpu video decoder
# dxstream:  dxvnpuenc: DEEPX vnpu video encoder
```

## GST_TRACERS for Profiling

```bash
# Frame rate tracer
GST_TRACERS="framerate" GST_DEBUG=GST_TRACER:7 gst-launch-1.0 ...

# Latency tracer
GST_TRACERS="latency" GST_DEBUG=GST_TRACER:7 gst-launch-1.0 ...

# Buffer flow stats
GST_TRACERS="stats" GST_DEBUG=GST_TRACER:7 gst-launch-1.0 ...

# Combined tracers
GST_TRACERS="framerate;latency" GST_DEBUG=GST_TRACER:7 gst-launch-1.0 ...
```

If GstShark is installed:

```bash
GST_TRACERS="cpuusage;proctime;interlatency;scheduletime;framerate" \
GST_DEBUG=GST_TRACER:7 gst-launch-1.0 ...
```

## Model-Specific Test Pipelines

`$MODELS` = `examples/assets/models` (downloaded by `examples/setup.sh`).

### Object Detection (ssd-mobilenetv2-lite)

```bash
gst-launch-1.0 videotestsrc num-buffers=30 ! video/x-raw,width=640,height=480 ! \
    dxinfer model-path=$MODELS/ssd-mobilenetv2-lite_300x300.dxnn keep-ratio=false \
        library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    fakesink
```

### Face Detection (ulfgfd-rfb)

```bash
gst-launch-1.0 videotestsrc num-buffers=30 ! video/x-raw,width=640,height=480 ! \
    dxinfer model-path=$MODELS/ulfgfd-rfb_240x320.dxnn keep-ratio=false color-format=bgr \
        library-file-path=libdxpp_det_rows.so \
        postprocess-params="labels=<face>,score_threshold=0.5,nms_threshold=0.3" ! \
    fakesink
```

### Pose Estimation (centerpose)

```bash
gst-launch-1.0 videotestsrc num-buffers=30 ! video/x-raw,width=640,height=480 ! \
    dxinfer model-path=$MODELS/centerpose_repvgg-a0_416x416.dxnn pad-value=0 \
        library-file-path=libdxpp_pose_center.so ! \
    fakesink
```

### Headless Validation (no display)

```bash
# Use fakesink instead of fpsdisplaysink for headless environments
gst-launch-1.0 ... ! dxosd ! fakesink sync=false

# Or check DISPLAY before choosing sink
if [ -z "$DISPLAY" ]; then
    SINK="fakesink sync=false"
else
    SINK="videoconvert ! fpsdisplaysink sync=false"
fi
```

## Test Script Structure

```bash
#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DX_STREAM_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# Test: Verify pipeline runs without errors
echo "=== Test: Single Network Object Detection ==="
MODEL_PATH="$DX_STREAM_ROOT/examples/assets/models/ssd-mobilenetv2-lite_300x300.dxnn"

if [ ! -f "$MODEL_PATH" ]; then
    echo "SKIP: Model not downloaded"
    exit 0
fi

# Run pipeline with limited frames
timeout 30 gst-launch-1.0 \
    videotestsrc num-buffers=10 ! video/x-raw,width=640,height=480 ! \
    dxinfer model-path=$MODEL_PATH keep-ratio=false \
        library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    fakesink sync=false

if [ $? -eq 0 ]; then
    echo "PASS"
else
    echo "FAIL"
    exit 1
fi
```

## Python Test with pydxstream Probes

```python
#!/usr/bin/env python3
"""Test metadata extraction with pydxstream."""

import gi
gi.require_version('Gst', '1.0')
from gi.repository import Gst, GLib

import pydxstream as dxs

Gst.init(None)


def probe_callback(pad, info):
    frame = dxs.get_frame(info.get_buffer())
    if frame:
        for obj in frame.objects:
            print(f"  {obj.label_name} conf={obj.confidence:.2f} box={obj.box}")
    return Gst.PadProbeReturn.OK


pipeline = Gst.parse_launch("... ! dxinfer name=inf ... ! fakesink")
inf = pipeline.get_by_name("inf")
inf.get_static_pad("src").add_probe(
    Gst.PadProbeType.BUFFER, probe_callback
)

pipeline.set_state(Gst.State.PLAYING)
loop = GLib.MainLoop()
loop.run()
```

## Continuous Integration Patterns

```bash
# 1. Check plugin registration
gst-inspect-1.0 dxinfer > /dev/null 2>&1 || { echo "FAIL: dxinfer not registered"; exit 1; }

# 2. Validate all pipeline scripts parse correctly
for script in dx-agent-dev/*/run_*.sh; do
    bash -n "$script" || { echo "FAIL: syntax error in $script"; exit 1; }
done

# 3. Check postprocess libraries export the dxpp entry
for lib in /opt/deepx/stream/lib/dxpp/libdxpp_*.so; do
    nm -D "$lib" | grep -q dxpp_postproc_entry || { echo "FAIL: dxpp_postproc_entry not exported in $lib"; exit 1; }
done
```
