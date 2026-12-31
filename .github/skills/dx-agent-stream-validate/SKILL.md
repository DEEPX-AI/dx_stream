---
name: dx-agent-stream-validate
description: Pipeline validation for dx_stream
---

<!-- AUTO-GENERATED from .deepx/ — DO NOT EDIT DIRECTLY -->
<!-- Source: .deepx/skills/dx-agent-stream-validate/SKILL.md -->
<!-- Run: dx-agent-gen generate -->

# Skill: dx_stream Pipeline Validation

> **This skill document is sufficient.** Read this FIRST before exploring source code.

## Overview

Validate dx_stream pipeline applications for correctness, completeness, and runtime
readiness. Covers static analysis, property validation, and smoke testing.

## Usage

Invoke with `/dx-agent-stream-validate` to run pipeline validation. Can be used standalone
or as part of the `/dx-agent-runtime-validate` feedback loop.

```bash
# Validate a specific pipeline script
python3 .deepx/scripts/validate_app.py <script.sh>

# Validate .deepx/ framework integrity
python3 .deepx/scripts/validate_framework.py
```

## Validation Levels

### Level 1: Static Analysis (No NPU Required)

Checks that can run without hardware:

```bash
# 1. Shell script syntax
bash -n run_<app>.sh

# 2. Python script syntax
python3 -m py_compile pipeline.py

# 3. GStreamer element registration
gst-inspect-1.0 dxinfer > /dev/null 2>&1

# 4. Postprocess library exists (dxpp name or absolute user .so)
ls /opt/deepx/stream/lib/dxpp/libdxpp_det_rows.so   # built-in dxpp
nm -D /abs/libmy_pp.so | grep -q dxpp_postproc_entry # user .so

# 5. Path resolution in run_<app>.sh (dx-agent-dev context)
#    Scripts are 2 levels below dx_stream root; models are in examples/assets/models
bash -c 'source run_<app>.sh --dry-run 2>/dev/null; [ -d "$DX_STREAM_ROOT/examples" ]' \
  || echo "FAIL: DX_STREAM_ROOT does not resolve to the dx_stream root"

# 5b. No 3.x elements/properties (removed in 4.0)
grep -nE 'dxpreprocess|dxpostprocess|dxrate|dxvnpuoverlay|preprocess-id|secondary-mode|function-name' \
  pipeline.py run_<app>.sh && echo "FAIL: 3.x construct found"

# 6. x264enc must have tune=zerolatency (prevents pipeline deadlock — pitfall #14)
grep -q 'x264enc' pipeline.py run_<app>.sh 2>/dev/null \
  && { grep -q 'tune=zerolatency' pipeline.py run_<app>.sh 2>/dev/null \
       || echo "FAIL: x264enc found without tune=zerolatency — pipeline will deadlock"; }

# 7. DX-H1 V-NPU optional capability (only for V-NPU-targeted pipelines)
if grep -qE 'dxvnpu(dec|enc)|infer-backend=vnpu' pipeline.py run_<app>.sh 2>/dev/null; then
  gst-inspect-1.0 dxvnpudec > /dev/null 2>&1 || echo "FAIL: dxvnpudec unavailable; install libdxvnpu (meson -Dvnpu)"
  gst-inspect-1.0 dxvnpuenc > /dev/null 2>&1 || echo "FAIL: dxvnpuenc unavailable; install libdxvnpu (meson -Dvnpu)"
fi
```

### Level 2: Property Validation

For V-NPU-targeted pipelines, verify `dxinfer infer-backend=vnpu` only after
`libdxvnpu` is installed. `dxinfer preprocessor=auto` falls back to software
when the V-NPU or RGA image path is unavailable.

The full rule set is in `.deepx/scripts/validate_app.py` (removed 3.x constructs,
unique `inference-id`, secondary `target-inference-id`, queue after each
`dxoutputselector`/`tee` branch, absolute `model-path`, broker ordering). The core
id check, for reference:

```python
def validate_inference_ids(infer_elements):
    """infer_elements: list of dicts of dxinfer properties."""
    errors = []
    ids = [i.get('inference-id', '0') for i in infer_elements]
    if len(set(ids)) != len(ids):
        errors.append(f"dxinfer inference-id values are not unique: {ids}")
    primary = {i.get('inference-id', '0') for i in infer_elements
               if i.get('mode', 'primary') == 'primary'}
    for i in infer_elements:
        if i.get('mode') == 'secondary' and i.get('target-inference-id') not in primary:
            errors.append("secondary dxinfer target-inference-id has no primary dxinfer")
    return errors
```

### Level 3: Smoke Test (NPU Required)

```bash
# Run pipeline with test source and limited frames
timeout 30 gst-launch-1.0 \
    videotestsrc num-buffers=10 ! video/x-raw,width=640,height=480 ! \
    dxinfer model-path=$MODEL_PATH library-file-path=$POSTPROCESS_LIB ! \
    fakesink sync=false

echo "Exit code: $?"
```

### Level 3.5: Headless / Display Fallback Validation (No NPU Required)

Verify the pipeline handles headless environments correctly:

```bash
# 1. pipeline.py has --headless flag or DISPLAY check
grep -qE '(--headless|DISPLAY)' pipeline.py \
  || echo "FAIL: pipeline.py missing --headless flag or DISPLAY check"

# 2. run_<app>.sh has DISPLAY check with fakesink fallback
grep -qE 'DISPLAY.*fakesink' run_<app>.sh \
  || echo "FAIL: run_<app>.sh missing DISPLAY/fakesink fallback"

# 3. Headless smoke test — pipeline should not crash with unset DISPLAY
unset DISPLAY
timeout 10 python3 pipeline.py --input test.mp4 --model model.dxnn \
  --postprocess-lib libdxpp_det_rows.so \
  --headless 2>&1 | grep -qi 'error.*display' \
  && echo "FAIL: pipeline crashes without DISPLAY" \
  || echo "PASS: headless mode works"
```

### Level 4: Performance Validation

```bash
# FPS measurement
GST_TRACERS="framerate" GST_DEBUG=GST_TRACER:7 \
    gst-launch-1.0 ... ! fpsdisplaysink sync=false

# Latency measurement
GST_TRACERS="latency" GST_DEBUG=GST_TRACER:7 \
    gst-launch-1.0 ...
```

## GStreamer Debug Patterns

```bash
# Element-specific debugging
GST_DEBUG=dxinfer:5 gst-launch-1.0 ...        # dxinfer verbose (pre/post errors)
GST_DEBUG=dxtracker:5 gst-launch-1.0 ...       # dxtracker verbose

# Caps negotiation debugging
GST_DEBUG=GST_CAPS:4 gst-launch-1.0 ...

# All dx_stream elements
GST_DEBUG=dx*:4 gst-launch-1.0 ...
```

## Required Files Checklist

| File | Required | Description |
|---|---|---|
| `run_<app>.sh` or `pipeline.py` | Yes | Pipeline script |
| `<model>.dxnn` | Yes | Model file |
| `libdxpp_*.so` or user .so | Yes | Postprocess library (`library-file-path`) |
| `msgconv` user .so | Optional | `dxmsgconv config-file-path` (custom message format) |
| `/etc/dxstream/broker_*.cfg` | If broker | Broker connection config |

## Common Validation Failures

| Symptom | Cause | Fix |
|---|---|---|
| "No such element" | Plugin not registered | Install the 4.0 deb or `scripts/build.sh --install`; remove the 3.x `~/.bashrc` block |
| Pipeline stalls | No queue on a `dxoutputselector`/`tee` branch | Add `queue` at the start of each branch |
| No secondary results | `target-inference-id` mismatch | Match the primary `inference-id` |
| postprocess errors / no objects | Wrong library for model | Check `library-file-path` matches model (see `examples/run_demo.sh`) |
| "Could not link" | Caps incompatibility | Add videoconvert or dxconvert |
| "No such file" in run script | Wrong DX_STREAM_ROOT path | Use dx-agent-dev path template (pitfall #13) |
| Pipeline deadlocks with x264enc | Missing tune=zerolatency | Add `tune=zerolatency` to x264enc (pitfall #14) |
