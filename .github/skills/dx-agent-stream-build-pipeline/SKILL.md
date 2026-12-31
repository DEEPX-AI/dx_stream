---
name: dx-agent-stream-build-pipeline
description: Build GStreamer pipeline application for dx_stream
---

<!-- AUTO-GENERATED from .deepx/ — DO NOT EDIT DIRECTLY -->
<!-- Source: .deepx/skills/dx-agent-stream-build-pipeline/SKILL.md -->
<!-- Run: dx-agent-gen generate -->

# Skill: Build dx_stream Pipeline Application

> **This skill document is sufficient.** Read this FIRST before exploring source code.
> Only read source files if this document lacks the specific information you need.

## Overview

Build a GStreamer pipeline application for real-time video processing on DEEPX NPU.
This skill covers all 5 pipeline categories with complete templates and patterns.

## Output Isolation (MUST FOLLOW)

All AI-generated pipeline applications MUST be created under `dx-agent-dev/`, NOT
in production directories. This prevents accidental modification of existing pipelines.

### Session Directory

```
dx-agent-dev/<YYYYMMDD-HHMMSS>_<model>_<pipeline_category>/
├── session.json          # Build metadata
├── README.md             # How to run this pipeline
├── pipeline.py           # Python pipeline script
├── run_<app>.sh           # Shell script wrapper
└── config/               # Pipeline-specific configs (optional)
```

### session.json Template

```jsonc
{
  "session_id": "<YYYYMMDD-HHMMSS>_<agent>_<model>_<category>",
  "created_at": "<ISO 8601 with local timezone — use datetime.now().astimezone().isoformat(timespec='seconds')>",
  "model": "<DX inference model name — e.g. 'ssd-mobilenetv2-lite_300x300'>",
  // ⚠ HARD ERROR: This is the DXNN model name deployed (e.g., "ssd-mobilenetv2-lite_300x300", "mobilenetv1_224x224").
  // NOT the AI agent name. Writing "claude-sonnet-4.6", "gpt-4.1", or any AI model name
  // here will cause test_session_json_model_is_dx_model to FAIL.
  "pipeline_category": "<single_model|multi_model|cascaded|parallel|broker> (use underscores, NOT hyphens)",
  "task": "<Object Detection|Pose Estimation|Segmentation|Classification>",
  "postprocess_lib": "<libdxpp_xxx.so or user .so>",
  "tracker": "<dxtracker|none>",
  "input_size": "<WxH e.g. 300x300>",
  "status": "complete",
  "notes": "<any relevant notes>"
}
```

**`session_id` MUST contain the agent identifier (R81).** Format: `YYYYMMDD-HHMMSS_<agent>_<model>_<task>`
where `<agent>` is one of: `claude`, `codex`, `copilot`, `cursor`, `opencode`.

```jsonc
// CORRECT:  "session_id": "20260429-155626_copilot_ssd-mobilenetv2-lite_cascaded"
// WRONG:    "session_id": "20260429-155626_ssd-mobilenetv2-lite_cascaded"  ← missing agent identifier
```

**`created_at` MUST include timezone offset.** Do NOT use `datetime.now().strftime(...)` without appending
timezone — downstream ISO 8601 parsers will reject timestamps without an offset.

```python
# Correct — includes +09:00 or equivalent local offset:
"created_at": datetime.now().astimezone().isoformat(timespec='seconds')

# Wrong — missing timezone:
"created_at": datetime.now().strftime('%Y-%m-%dT%H:%M:%S')
```

### When to Use Production Path

Only create files in production directories when the user EXPLICITLY says:
- "Add this to the production codebase"
- "Create this in the examples directory"
- "Make this a permanent addition"

Default behavior: ALWAYS use `dx-agent-dev/`.

## Usage

Invoke with `/dx-agent-stream-build-pipeline` or ask the dx-stream-builder agent.
Specify the pipeline category (single-model, multi-model, cascaded, parallel,
or broker), the model name, and the input source type.

## Template Compliance (MANDATORY)

The templates in this document are battle-tested against the actual dx_stream
runtime. Generated code MUST follow these templates exactly.

### Rules

1. **Follow the template structure** — use the template as the baseline for correctness.
   User-requested additions and modifications are allowed. Do NOT add unrequested
   features (no custom logging format, no FPS overlay unless asked)
2. **Default: single output sink** — `fpsdisplaysink` OR `fakesink`. If the user
   requests file output, replace the display sink with
   `videoconvert ! x264enc bitrate=4000 speed-preset=ultrafast tune=zerolatency ! h264parse ! mp4mux ! filesink location=...`
3. **`--output` / `tee` is RECOMMENDED for detection pipelines** — Detection
   pipelines SHOULD include the `--output` argument in `parse_args()` and the `tee`
   code path for simultaneous display+recording, unless the user explicitly excludes
   it. When included, use the `tee name=t` pattern:
   ```
   tee name=t \
     t. ! queue ! videoconvert ! fpsdisplaysink sync=false \
     t. ! queue ! videoconvert ! x264enc bitrate=4000 speed-preset=ultrafast tune=zerolatency ! h264parse ! mp4mux ! filesink location=output.mp4
   ```
   **CRITICAL: `x264enc` MUST include `tune=zerolatency`** — see Pitfall #14
4. **English log messages** — all `logger.info`/`logger.error` messages in English,
   matching the style of existing examples
5. **`--headless` flag** — always include it in `pipeline.py`. Additionally check
   `DISPLAY` env as fallback (see template)
7. **`run_<app>.sh` MUST delegate to `pipeline.py`** — the shell wrapper MUST invoke
   `python pipeline.py` with `--input` and `--model` arguments. Embedding `gst-launch-1.0`
   inline in `run_<app>.sh` is PROHIBITED (see Anti-Patterns below). The test
   `test_run_script_invokes_pipeline` enforces this and will fail on inline gst-launch.
8. **Path resolution** — `run_<app>.sh` uses `DX_STREAM_ROOT` (2 levels up from
   `dx-agent-dev/<session>/`), NOT the production 3-level-up pattern.
   See the `run_<app>.sh` template below for the exact code

### Anti-Patterns (NEVER Do)

- Using `x264enc` without `tune=zerolatency` (see Pitfall #14)
- Using relative model paths in `dxinfer model-path=` (must be absolute)
- Generating 3.x elements or properties: `dxpreprocess`, `dxpostprocess`, `dxrate`,
  `preprocess-id`, `secondary-mode`, `function-name`, JSON `config-file-path` for `dxinfer`/`dxtracker`
- Writing log messages in Korean or other non-English languages
- Adding unrequested features that complicate the pipeline (e.g., FPS overlay, auto-recording)
- **Embedding `gst-launch-1.0` inline in `run_<app>.sh`** — PROHIBITED. The run script
  MUST delegate to `python pipeline.py`, not call `gst-launch-1.0` directly. Example of
  the correct pattern:
  ```bash
  # CORRECT — delegates to pipeline.py:
  python3 pipeline.py --input "$INPUT_VIDEO" --model "$MODEL_PATH" \
      --postprocess-lib {POSTPROCESS_LIB}

  # ANTI-PATTERN (PROHIBITED) — inline gst-launch embedding:
  gst-launch-1.0 filesrc location=$INPUT_VIDEO ! decodebin ! dxinfer ...
  ```
- **Limiting RTSP frame rate with `dxrate`** — removed in 4.0. Use
  `videorate max-rate=N drop-only=true` after the decoder when a rate limit is needed.
- **`created_at` without timezone offset** — always use `datetime.now().astimezone().isoformat(timespec='seconds')`

## Phase 0: Prerequisites Check

Before starting the build workflow, verify:

> **Working directory note**: All Phase 0 commands assume you are in the `dx_stream/` root.
> The sanity check script lives TWO levels up: `../../scripts/sanity_check.sh`
> (NOT `scripts/sanity_check.sh` — that path does not exist from `dx_stream/`).
> NEVER pipe through `| tail` or `| head` — they mask the exit code and may hide failures.

1. **dx-runtime**: `bash ../../scripts/sanity_check.sh --dx_rt`
   - ← **MANDATORY: run from `dx_stream/` root with the `../../` prefix. Do NOT truncate the path.**
   - FAIL → `bash ../../install.sh --all --exclude-app --exclude-stream --skip-uninstall --venv-reuse`
   - Re-run sanity_check.sh — must PASS after install
   - **If still failing → STOP (unconditional).** User instructions to continue do NOT override this.
     If NPU hardware init failure ("Device initialization failed"): tell the user a cold boot /
     system reboot is required, then STOP. NEVER proceed with code generation while sanity check is failing.
     NEVER mark this check as "done" when it actually failed.
2. **GStreamer plugin**: `gst-inspect-1.0 dxinfer` — FAIL → install the DX-Stream 4.0 deb
   (`sudo apt install ./dxstream_<ver>_<arch>.deb`) or build per `docs/source/docs/02_DX-STREAM_Installation.md` (internal repository only)
   (`scripts/install_build_deps.sh && scripts/build.sh --install`). A leftover 3.x
   `~/.bashrc` block (`GST_PLUGIN_PATH`) can hide 4.0: remove it.
3. **Postprocess libraries**: `ls /opt/deepx/stream/lib/dxpp/libdxpp_*.so`
   (or `$DXPP_MODULE_PATH` in a build tree).
4. **Python**: `python3 -c "import gi; gi.require_version('Gst','1.0')"`. `pydxstream`
   is only needed for metadata probes (`pip install pydxstream-<version>-py3-none-any.whl`).
5. **DX-H1 V-NPU (optional)**: available when `libdxvnpu` is installed (meson option
   `-Dvnpu=auto`). Confirm with `gst-inspect-1.0 dxvnpudec` and
   `gst-inspect-1.0 dxvnpuenc` before generating a hardware-codec pipeline.

## Prerequisites

- DX-RT installed and NPU detected (`dxrt-cli -s`)
- GStreamer plugin registered (`gst-inspect-1.0 dxinfer`)
- Example models downloaded (`examples/setup.sh` → `examples/assets/models/`)

## Quick Reference

### DX-H1 V-NPU Usage

- `dxvnpudec`/`dxvnpuenc` exist only when `libdxvnpu` is installed.
- Set `dxinfer infer-backend=vnpu` only for a V-NPU-specific deployment; keep the
  default `infer-backend=auto` when the pipeline must also run on DX-RT.
- `dxvnpudec ! dxinfer infer-backend=vnpu` is zero-copy (primary, no `roi`, model width a
  multiple of 64).

### Example Models (examples/setup.sh)

| Task | Model | `library-file-path` | `postprocess-params` | Other `dxinfer` properties |
|---|---|---|---|---|
| Object Detection | `ssd-mobilenetv2-lite_300x300` | `libdxpp_det_rows.so` | `labels=voc` | `keep-ratio=false` |
| Face Detection | `ulfgfd-rfb_240x320` | `libdxpp_det_rows.so` | `labels=<face>,score_threshold=0.5,nms_threshold=0.3` | `keep-ratio=false color-format=bgr` |
| Pose Estimation | `centerpose_repvgg-a0_416x416` | `libdxpp_pose_center.so` | | `pad-value=0` |
| Instance Segmentation | `yolact_regnet-x800mf_512x512` | `libdxpp_inst_proto.so` | `labels=coco` | `pad-value=114` |
| Semantic Segmentation | `deeplabv3plus_mobilenetv2_512x512` | `libdxpp_seg_map.so` | | `keep-ratio=false` |
| Depth Estimation | `fastdepth_224x224` | `libdxpp_depth_map.so` | | `keep-ratio=false color-format=bgr` |
| Classification | `mobilenetv1_224x224` | `libdxpp_cls_topk.so` | `labels=imagenet` | `keep-ratio=false` |

Source: `examples/README.md`, `examples/run_demo.sh` (`--print` shows the exact pipeline).
YOLO-family models have no built-in postprocess in 4.0: they need a user .so
(see "Template: Custom Postprocess Library").

### Core Pipeline Pattern

```
source → decodebin → dxinfer → dxtracker → dxosd → sink
```

> **dxtracker is RECOMMENDED for object-detection pipelines.** It needs no config file;
> tune it with properties (`det-thresh`, `max-age`, `min-hits`, ...). The user may
> explicitly exclude it.

---

## Template: pipeline.py (Python GStreamer Pipeline)

```python
#!/usr/bin/env python3
"""dx_stream pipeline: {TASK} with {MODEL}."""

import argparse
import logging
import os
import sys

import gi
gi.require_version('Gst', '1.0')
from gi.repository import Gst, GLib

logger = logging.getLogger(__name__)


def parse_args():
    parser = argparse.ArgumentParser(
        description='{TASK} pipeline using {MODEL} on DEEPX NPU')
    parser.add_argument('--input', required=True,
                        help='Input source: file path, /dev/videoN, or RTSP URI')
    parser.add_argument('--model', required=True,
                        help='Absolute path to .dxnn model file')
    parser.add_argument('--postprocess-lib', required=True,
                        help='dxpp library name (e.g. libdxpp_det_rows.so) or absolute .so path')
    parser.add_argument('--postprocess-params', default='{POSTPROCESS_PARAMS}',
                        help='dxinfer postprocess-params (e.g. labels=voc)')
    parser.add_argument('--infer-props', default='{INFER_PROPS}',
                        help='Extra dxinfer properties (e.g. "keep-ratio=false")')
    parser.add_argument('--no-tracker', action='store_true',
                        help='Do not insert dxtracker')
    parser.add_argument('--max-rate', type=int, default=0,
                        help='Limit input frame rate (videorate drop-only); 0 = off')
    parser.add_argument('--headless', action='store_true',
                        help='Run without display (use fakesink)')
    parser.add_argument('--output', default=None,
                        help='Output MP4 file path (enables file recording)')
    return parser.parse_args()


def build_source_string(input_path):
    """Build source element string from input specification."""
    if input_path.startswith('rtsp://'):
        return f'rtspsrc location={input_path} ! decodebin'
    if input_path.startswith('/dev/video'):
        return f'v4l2src device={input_path} ! videoconvert'
    return f'filesrc location="{os.path.abspath(input_path)}" ! decodebin'


def build_pipeline_string(args):
    """Compose the full GStreamer pipeline string."""
    source = build_source_string(args.input)
    if args.max_rate > 0:
        source += f' ! videorate max-rate={args.max_rate} drop-only=true'

    infer = (f'dxinfer model-path="{os.path.abspath(args.model)}" '
             f'library-file-path={args.postprocess_lib} {args.infer_props}')
    if args.postprocess_params:
        infer += f' postprocess-params="{args.postprocess_params}"'
    tracker = '' if args.no_tracker else 'dxtracker ! '

    file_enc = 'videoconvert ! x264enc bitrate=4000 speed-preset=ultrafast tune=zerolatency ! h264parse ! mp4mux'
    headless = args.headless or not (os.environ.get('DISPLAY') or os.environ.get('WAYLAND_DISPLAY'))
    if args.output:
        if headless:
            sink = f'{file_enc} ! filesink location={args.output}'
        else:
            sink = (f'tee name=t '
                    f't. ! queue ! videoconvert ! fpsdisplaysink sync=false '
                    f't. ! queue ! {file_enc} ! filesink location={args.output}')
    elif headless:
        sink = 'fakesink sync=false'
    else:
        sink = 'videoconvert ! fpsdisplaysink sync=false'

    return f'{source} ! {infer} ! {tracker}dxosd ! {sink}'


def on_bus_message(bus, message, loop):
    """Handle GStreamer bus messages."""
    msg_type = message.type
    if msg_type == Gst.MessageType.EOS:
        logger.info("End of stream")
        loop.quit()
    elif msg_type == Gst.MessageType.ERROR:
        err, debug = message.parse_error()
        logger.error("Pipeline error: %s\n%s", err.message, debug)
        loop.quit()
    elif msg_type == Gst.MessageType.WARNING:
        warn, debug = message.parse_warning()
        logger.warning("Pipeline warning: %s\n%s", warn.message, debug)
    return True


def main():
    args = parse_args()
    Gst.init(None)

    pipeline_str = build_pipeline_string(args)
    logger.info("Pipeline: %s", pipeline_str)

    try:
        pipeline = Gst.parse_launch(pipeline_str)
    except GLib.Error as e:
        logger.error("Failed to parse pipeline: %s", e.message)
        sys.exit(1)

    loop = GLib.MainLoop()

    bus = pipeline.get_bus()
    bus.add_signal_watch()
    bus.connect('message', on_bus_message, loop)

    pipeline.set_state(Gst.State.PLAYING)
    logger.info("Pipeline running. Press Ctrl+C to stop.")

    try:
        loop.run()
    except KeyboardInterrupt:
        logger.info("Interrupted by user")
    finally:
        pipeline.set_state(Gst.State.NULL)
        logger.info("Pipeline stopped")


if __name__ == '__main__':
    logging.basicConfig(
        level=logging.INFO,
        format='%(asctime)s [%(levelname)s] %(name)s: %(message)s')
    main()
```

---

## Template: run_<app>.sh (Shell Script Wrapper)

> **CRITICAL — Delegation Rule**: `run_<app>.sh` MUST invoke `python pipeline.py`.
> Do NOT embed `gst-launch-1.0` inline — this fails `test_run_script_invokes_pipeline`.
>
> **CRITICAL — Path Resolution**: This script lives in `dx-agent-dev/<session>/`,
> which is **2 levels below** `dx_stream/` root. Do NOT copy the `SRC_DIR` calculation
> from other scripts. Always use the pattern below.

```bash
#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# ─── Path Resolution (dx-agent-dev context) ─────────────────────
# This script is at: dx_stream/dx-agent-dev/<session>/run_<app>.sh
DX_STREAM_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ASSETS="$DX_STREAM_ROOT/examples/assets"

# ─── Model Auto-Download ───────────────────────────────────────────
MODEL_PATH="$ASSETS/models/{MODEL}.dxnn"
if [ ! -f "$MODEL_PATH" ]; then
    echo "[INFO] {MODEL}.dxnn not found. Running examples/setup.sh..."
    "$DX_STREAM_ROOT/examples/setup.sh"
    [ -f "$MODEL_PATH" ] || { echo "[ERROR] Failed to download {MODEL}.dxnn"; exit 1; }
fi

# ─── Input Video ───────────────────────────────────────────────────
# Task-aware sample video (examples/assets/videos): detection: cctv-city-road.mov,
# face, pose: dance-group.mov, classification: dogs.mp4
INPUT_VIDEO="${1:-$ASSETS/videos/{VIDEO}}"
if [ ! -f "$INPUT_VIDEO" ] && [[ "$INPUT_VIDEO" != rtsp://* ]]; then
    echo "[ERROR] Input video not found: $INPUT_VIDEO"
    exit 1
fi

# ─── Run pipeline.py ──────────────────────────────────────────────
# MANDATORY: delegate to pipeline.py — do NOT embed gst-launch-1.0 inline
python3 "$SCRIPT_DIR/pipeline.py" \
    --input "$INPUT_VIDEO" \
    --model "$MODEL_PATH" \
    --postprocess-lib {POSTPROCESS_LIB}
```

---

## Template: README.md (Session Documentation)

> Every session directory MUST include a README.md. This is the primary entry point
> for anyone who opens the directory — without it, users cannot run the pipeline.

````markdown
# {TASK} Pipeline — {MODEL}

> Generated by dx_stream Pipeline Builder on {DATE}.

## Prerequisites

### 1. DX-Stream 4.0 and the NPU runtime

```bash
# Verify the GStreamer plugin is registered
gst-inspect-1.0 dxinfer
```

If `dxinfer` is not found, install the DX-Stream 4.0 deb or build it (see `docs/source/docs/02_DX-STREAM_Installation.md`, internal repository only).
`dxinfer` also needs DX-RT v2 (`dxrt-v2`, `dxnio`) or, on DX-H1, `libdxvnpu`.

### 2. Model Download

```bash
../../examples/setup.sh     # models -> examples/assets/models, videos -> examples/assets/videos
```

## How to Run

> **RULE**: Never use `/path/to/<model>.dxnn` or `/path/to/video.mp4` in generated
> run commands, README examples, or run.sh scripts. Always use **real paths** resolved
> from the session directory or from known sample/model locations.

### Option A: Shell script (recommended)

```bash
# Display output (requires X11/Wayland)
bash run_{APP_NAME}.sh

# With custom input video (use actual sample video path)
bash run_{APP_NAME}.sh ../../examples/assets/videos/dogs.mp4
```

### Option B: Python script

```bash
MODEL_PATH="$(realpath ../../examples/assets/models/{MODEL}.dxnn)"
python3 pipeline.py \
    --input ../../examples/assets/videos/{VIDEO} \
    --model "$MODEL_PATH" \
    --postprocess-lib {POSTPROCESS_LIB}
```

### Model Path Resolution (GStreamer requires absolute paths)

GStreamer `model-path` property requires an **absolute filesystem path**. In run scripts:
1. Check `examples/assets/models/<model>.dxnn` from dx_stream root
2. Use `realpath` to convert relative to absolute: `MODEL="$(realpath <relative_path>)"`

### Headless Mode (SSH / no display)

```bash
python3 pipeline.py --input video.mp4 --model model.dxnn \
    --postprocess-lib libdxpp_det_rows.so --headless
```

## Files

| File | Description |
|------|-------------|
| `session.json` | Build metadata (timestamp, model, category) |
| `README.md` | This file |
| `pipeline.py` | Python GStreamer pipeline script |
| `run_{APP_NAME}.sh` | Shell wrapper that runs `pipeline.py` |

## Pipeline Diagram

```
source → decodebin → dxinfer → dxtracker → dxosd → sink
```
````

---

## Template: Custom Postprocess Library

A user postprocess .so implements `dxpp_postproc_entry()` from `dxpp/dxpp_postproc.h`
(dx-postprocess, MIT; installed in `/opt/deepx/stream/include`). Start from the working
sample `subprojects/dxpp/examples/custom_postprocess/custom_postprocess.c` and the
interface rules in `docs/source/docs/04_Writing_Your_Own_Application.md` (user .so section, internal repository only). Do not invent a 3.x-style
`PostProcess(...)` function or `function-name`.

```c
#include <dxpp/dxpp_postproc.h>

static int my_create(const dxpp_model_view_t *m, const char *config_json, void **ctx);
static int my_process(void *ctx, const dxpp_tensor_view_t *in, uint32_t n,
                      const dxpp_result_view_t **out);
static void my_destroy(void *ctx);
static const char *my_last_error(void *ctx);

static const dxpp_postproc_t my_pp = {
    sizeof(dxpp_postproc_t), my_create, my_process, my_destroy, my_last_error,
};

DXPP_EXPORT const dxpp_postproc_t *dxpp_postproc_entry(void) { return &my_pp; }
```

- `config_json` is `postprocess-params` converted to JSON.
- Boxes are in model-input coordinates; `dxinfer` maps them back to the frame.

### Build Instructions

```bash
gcc -shared -fPIC -fvisibility=hidden -I/opt/deepx/stream/include \
    my_postprocess.c -o libmy_postprocess.so
# use: dxinfer library-file-path=$PWD/libmy_postprocess.so postprocess-params=...
```

---

## Pipeline Patterns by Category

### Single Network

Simplest pattern. One source, one model, display output.

```bash
gst-launch-1.0 filesrc location=/abs/video.mp4 ! decodebin ! \
    dxinfer model-path=/abs/ssd-mobilenetv2-lite_300x300.dxnn keep-ratio=false \
        library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    dxosd ! videoconvert ! fpsdisplaysink sync=false
```

### Multi-Stream (shared inference)

`dxinputselector` bundles N inputs into one `dxinfer`; `dxoutputselector` splits them back.
Put a `queue` after each `out.src_N`; resize with `dxscale` after `dxoutputselector`.
See `.deepx/instructions/gstreamer-pipeline.md` Pattern 3 and `examples/run_demo.sh 7 --print`.

### Tracking

```bash
... ! dxinfer ... ! dxtracker ! dxosd ! ...
```

### Secondary Mode (Cascade)

Primary `dxinfer inference-id=1` → `dxtracker` → secondary
`dxinfer mode=secondary inference-id=2 target-inference-id=1` → `dxosd`.
Several secondary models: `tee` → one branch per model → `dxgather` → `dxosd`.

### RTSP

`rtspsrc location=rtsp://... ! decodebin` per camera into `dxinputselector`.
`captureTime` in messages needs GStreamer 1.22+ and `rtspsrc add-reference-timestamp-meta=true`.

### Broker

`dxmsgconv ! dxmsgbroker broker-name=mqtt|kafka conn-info=host:port topic=<t>` at the end.

---

## inference-id Guide

```
dxinfer(inference-id=1)                                    [primary detector]
dxinfer(mode=secondary, inference-id=2, target-inference-id=1)   [classifier on detector objects]
dxinfer(mode=secondary, inference-id=3, target-inference-id=1, target-class-id=0)
```

Rules:
- Give each `dxinfer` a distinct `inference-id` (objects and attributes carry it).
- A secondary `dxinfer` selects its input objects with `target-inference-id`
  (and optionally `target-class-id`, `min-object-width/height`).
- There is no `preprocess-id`: preprocessing is inside `dxinfer`.

---

## Cascaded Pipeline Requirements (pipeline_category: cascaded)

When `pipeline_category` is `cascaded`, the following are **MANDATORY** in addition
to the standard single-model requirements. The E2E tests verify all of these:

1. **`mode=secondary`** — set on the `dxinfer` of the secondary stage, with
   `target-inference-id=<primary inference-id>`. `dxinfer` crops and preprocesses each
   object from the primary stage itself (no separate ROI element).

2. **Two `dxinfer` stages** — one for primary detection (e.g., ssd-mobilenetv2-lite), one for
   secondary classification (e.g., mobilenetv1).
   The test `test_pipeline_has_two_inference_stages` verifies this.

3. **`pipeline_category: "cascaded"`** in `session.json` — the test
   `test_session_json_pipeline_category_is_cascaded` checks for this exact value.

4. **`tee` + `dxgather`** (only with two or more secondary models) — branch the stream
   after `dxtracker`, run one secondary `dxinfer` per branch, merge with `dxgather`
   before `dxosd`.

### Cascaded Pipeline Pattern

```
source → decodebin → dxinfer(inference-id=1) [primary detection]
       → dxtracker
       → dxinfer(mode=secondary, inference-id=2, target-inference-id=1) [classification]
       → dxosd → sink
```

ROI extraction for secondary inference is handled **automatically** by `dxinfer`
when `mode=secondary`.

> **Reference**: `docs/source/docs/Pipeline_Example/05_03_Secondary-Inference.md` (internal repository only)

### Cascaded session.json Example

> **`model` field — CORRECT vs WRONG (R76):**
>
> ```
> "model": "ssd-mobilenetv2-lite_300x300" ← CORRECT — the DXNN model name being deployed
> "model": "claude-sonnet-4.6" ← WRONG — AI agent's own model identifier
> "model": "gpt-4.1"           ← WRONG — AI agent's own model identifier
> "model": "gemini-pro"        ← WRONG — AI agent's own model identifier
> ```
>
> The `model` field MUST contain the DX inference model name (e.g. `ssd-mobilenetv2-lite_300x300`,
> `mobilenetv1_224x224`), NOT the name of the AI coding assistant running this session.

```jsonc
{
  "session_id": "YYYYMMDD-HHMMSS_<model>_cascaded",
  "created_at": "<ISO-8601-with-timezone>",
  "model": "ssd-mobilenetv2-lite_300x300",
  // ⚠ HARD ERROR: This is the DXNN model name deployed (e.g., "ssd-mobilenetv2-lite_300x300").
  // NOT the AI agent name. Writing "claude-sonnet-4.6", "gpt-4.1", or any AI model name
  // here will cause test_session_json_model_is_dx_model to FAIL.
  "pipeline_category": "cascaded",
  "task": "Object Detection + Classification",
  "secondary_model": "mobilenetv1_224x224",
  "postprocess_lib": "libdxpp_det_rows.so",
  "secondary_postprocess_lib": "libdxpp_cls_topk.so",
  "tracker": "<dxtracker|none>",
  "input_size": "300x300",
  "secondary_input_size": "224x224",
  "status": "complete",
  "notes": "Primary: ssd-mobilenetv2-lite detection; Secondary: mobilenetv1 classification"
}
```

**The following fields are REQUIRED in every cascaded `session.json`:**
- `created_at` — ISO-8601 timestamp with local timezone
- `status` — must be `"complete"` when the session finishes
- `postprocess_lib` — shared object path for the primary model's postprocessor
- `secondary_postprocess_lib` — shared object path for the secondary model's postprocessor
- `tracker` — tracker element name (e.g. `"dxtracker"`) or `"none"` if not used

Omitting any of these fields produces an incomplete cascaded `session.json`.

> **CRITICAL**: `pipeline_category` MUST be `"cascaded"` — NOT `"single_model"`.
> Never copy `pipeline_category: "single_model"` from a single-model template for
> cascaded sessions. The test `test_session_json_pipeline_category_is_cascaded`
> will fail if this field contains any value other than `"cascaded"`.

### Pre-DONE Checklist (cascaded) — R58

Before outputting DONE for a cascaded session, verify ALL of the following exist:

- [ ] `pipeline.py` — verify `mode=secondary` and two `dxinfer` stages are present
- [ ] `run_cascaded.sh` (or `run_<app>.sh`) — verify it delegates to `pipeline.py`
- [ ] `session.json` — verify `pipeline_category="cascaded"` and `secondary_model` field are present
- [ ] `README.md` — **MANDATORY** (`test_readme_md_exists` WILL FAIL without it; do NOT skip)
- [ ] `setup.sh` — verify present (`test_setup_sh_exists` WILL FAIL without it)
- [ ] `run.sh` — verify present
- [ ] `session.log` — actual command output (never a hand-written summary)

> **R58 NOTE**: Cascaded sessions in fast autopilot mode frequently omit README.md
> and setup.sh because the agent focuses on pipeline.py and forgets documentation.
> These files are tested explicitly — a cascaded build without README.md or setup.sh
> is **incomplete** and MUST be corrected before outputting DONE.

---

## File Creation Checklist (MANDATORY HARD-GATE)

<HARD-GATE>
Before claiming the build is complete, ALL mandatory files MUST exist in the
session directory. If ANY mandatory file is missing, the build is NOT complete.
Do NOT skip this checklist. Do NOT treat it as optional.
</HARD-GATE>

### Mandatory Files (MUST create — no exceptions)

- [ ] `session.json` — build metadata (use template in "session.json Template" above)
- [ ] `README.md` — how to run this pipeline (use template in "README.md Template" below)
- [ ] `run_<app>.sh` — shell script wrapper that runs `pipeline.py` (use template above)
- [ ] `pipeline.py` — Python GStreamer pipeline script (use template above)
- [ ] `setup.sh` — environment setup (**MUST** detect/activate venv — see setup.sh template below)
- [ ] `run.sh` — one-command launcher (**MUST** use real model/video paths — see run.sh template below)
- [ ] `session.log` — actual command output (captured via tee, NOT a summary)
- [ ] `session.json session_id` contains agent identifier (`claude`/`codex`/`copilot`/`cursor`/`opencode`) — R81

### README.md Required Sections (HARD-GATE)

Every `README.md` MUST contain ALL of the following sections. Missing sections
are a test failure (`test_readme_has_pipeline_diagram`, `test_readme_has_files_section`):

- [ ] **Prerequisites** — GStreamer plugin check (`gst-inspect-1.0 dxinfer`), model download
- [ ] **How to Run** — `bash run_<app>.sh`, `python3 pipeline.py`, headless mode (`--headless`)
- [ ] **Pipeline Diagram** — ASCII `→` chain showing element flow (e.g., `source → decodebin → dxinfer → dxtracker → dxosd → sink`)
- [ ] **Configuration Table** — model name, task, input size, postprocess library
- [ ] **Files Table** — lists all generated artifacts: `pipeline.py`, `run_<app>.sh`, `session.json`, `README.md`, `setup.sh`, `run.sh`, `session.log`

### Conditional Files (create if applicable)

- [ ] Model downloaded: `examples/assets/models/<model>.dxnn`
- [ ] Postprocess library: `/opt/deepx/stream/lib/dxpp/` (or the user .so path)
- [ ] Broker config (if broker): `/etc/dxstream/broker_mqtt.cfg` or `broker_kafka.cfg`

### Verification Step

After creating all files, run this self-check:

```bash
SESSION_DIR="dx-agent-dev/<YYYYMMDD-HHMMSS>_<model>_<category>"
for f in session.json README.md run_*.sh pipeline.py; do
    [ -f "$SESSION_DIR/$f" ] && echo "OK: $f" || echo "MISSING: $f"
done

# model-path: accept absolute path (/...) or $VAR reference ($...)
MP=$(grep -oP 'model-path=\K\S+' "$SESSION_DIR"/run_*.sh 2>/dev/null | head -n1)
if [ -n "$MP" ]; then
    echo "$MP" | grep -qE '^[/$]' \
        && echo "model-path OK: $MP" \
        || { echo "model-path FAIL: $MP — must be absolute path or \$VAR reference"; exit 1; }
fi
```

If any mandatory file shows `MISSING`, create it before completing the build.

### session.log required content

`session.log` MUST contain output from **both** of the following stages, not just pipeline
runtime output. A pipeline that finishes in under 2 seconds produces only 4 lines of
Python logger output — that passes content checks, but pre-execution verification lines
make the log self-documenting and useful for debugging:

1. **Pre-execution checks** (at minimum one of):
   - Model path check: `ls -la "$MODEL_PATH"`
   - GStreamer element check: `gst-inspect-1.0 dxinfer 2>&1 | head -3`
   - Element factory count: `gst-inspect-1.0 dxinfer | grep -c factory`
2. **Pipeline execution output** — all stdout/stderr from `python pipeline.py`

Collect both stages with a single compound redirect:

```bash
{
  echo "=== Pre-execution checks ==="
  ls -la "$MODEL_PATH" 2>&1 || echo "[WARN] model path not found"
  gst-inspect-1.0 dxinfer 2>&1 | head -3
  echo "=== Pipeline execution ==="
  python pipeline.py --input "$INPUT_VIDEO" --model "$MODEL_PATH" \
      --postprocess-lib "$POSTPROCESS_LIB" 2>&1
} | tee session.log
```

> **IMPORTANT (R84)**: If your session.log contains only validation output (validate_app, gst-inspect, py_compile) and no GStreamer runtime lines, you have NOT completed the Verification Step — `python pipeline.py` has not been run.

> ⛔ **MANDATORY EXECUTION — HARD GATE (R72)**
> Running `gst-inspect-1.0` or the run-script validator is **NOT sufficient** to complete the session.
> The pipeline **MUST** be launched with `python pipeline.py ... 2>&1 | tee -a session.log`.
> If `session.log` does not contain the word `"Pipeline"` after this step, the session is **INCOMPLETE**.
> `test_session_log_has_pipeline_execution_evidence` **WILL FAIL** if this step is skipped.
> Completing validation and stopping WITHOUT running `python pipeline.py` is a **PROHIBITED anti-pattern** —
> validator output (`Validation: PASS`, `syntax: Shell syntax OK`) does NOT satisfy this gate.

> **MANDATORY — Explicit pipeline execution (R68):** `python pipeline.py` MUST be
> launched as a **separate, explicitly labelled step** in session.log. Running ONLY
> dx-stream's run-script validator (e.g., `validate_run_sh.py` or similar tools)
> without also running `python pipeline.py` is PROHIBITED. Validator output such as
> `[INFO] syntax: Shell syntax OK` and `Validation: PASS | 0 error(s)` does NOT
> contain GStreamer `Pipeline` output. `test_session_log_has_meaningful_content` WILL
> FAIL if the session.log contains only validator output. Use a separate tee block
> after any pre-checks:
>
> ```bash
> # MANDATORY: Explicit pipeline execution — MUST be a distinct step
> # Paste this output into the conversation to prove execution before DONE (R84)
> # Expected output must contain 'Pipeline' or 'PLAYING' or 'End of stream'
> # If output shows only import errors or is empty → fix pipeline.py first
> echo "=== pipeline execution ===" | tee -a session.log
> timeout 30 python pipeline.py \
>   --input "$INPUT_VIDEO" \
>   --model "$MODEL_PATH" \
>   --postprocess-lib "$POSTPROCESS_LIB" \
>   --headless \
>   2>&1 | tee -a session.log || true
>
> # Verify GStreamer output is present (session.log must contain "Pipeline")
> grep -q "Pipeline" session.log \
>   && echo "[OK] Pipeline keyword confirmed in session.log" | tee -a session.log \
>   || echo "[WARNING] Pipeline keyword not found — pipeline may not have executed" | tee -a session.log
> echo "=== pipeline.py execution verified ===" | tee -a session.log
> ```

This ensures `session.log` has substantive content (≥10 non-empty lines) regardless of
how quickly the pipeline finishes, satisfying `test_session_log_has_meaningful_content`.

> **Portable grep idiom (MANDATORY in all in-session verification scripts)**:
> Do NOT use `rg` (ripgrep) directly — it is not universally installed and its
> absence produces `rg: command not found` noise in `session.log`. Always use
> `grep` or the portable fallback:
> ```bash
> RG=$(command -v rg 2>/dev/null || echo grep)
> $RG "queue max-size-buffers" pipeline.py
> ```

#### Cascaded verification in session.log (R64)

For **cascaded** pipelines, add this self-check immediately before launching the
pipeline, and log the result to `session.log`:

```bash
grep -q "mode=secondary" pipeline.py \
  && echo "[OK] mode=secondary found in pipeline.py" | tee -a session.log \
  || { echo "[FAIL] mode=secondary missing — secondary stage not configured" | tee -a session.log; exit 1; }
```

This converts `session.log` into a self-verifying artifact: if `[OK] mode=secondary found`
appears in the log, it confirms the secondary inference stage is correctly configured.

#### ⛔ CASCADED HARD GATE — Pre-DONE self-check (R83)

**You MUST run these checks and show the `[MANDATORY-ALL-OK]` line in the conversation before outputting `[DX-AGENT-DEV: DONE ...]`. A DONE sentinel emitted without `[MANDATORY-ALL-OK]` evidence is INVALID.**

Before outputting `[DX-AGENT-DEV: DONE ...]`, run this compound self-check and paste the output into the conversation. If any check produces `[MANDATORY-FAIL]`, the session is **INCOMPLETE** — do NOT output DONE until the issue is resolved:

```bash
# ⛔ CASCADED MANDATORY CHECK — paste output into conversation before DONE (R83)
echo "=== Cascaded mandatory checks ===" | tee -a session.log
grep -q "mode=secondary" pipeline.py \
  && echo "[MANDATORY-OK] mode=secondary present in pipeline.py" | tee -a session.log \
  || { echo "[MANDATORY-FAIL] mode=secondary ABSENT — secondary stage not configured" | tee -a session.log; exit 1; }
grep -q "pipeline.py" run_cascaded*.sh run_*.sh 2>/dev/null \
  && echo "[MANDATORY-OK] run script delegates to pipeline.py" | tee -a session.log \
  || { echo "[MANDATORY-FAIL] run script uses inline gst-launch — do NOT emit DONE" | tee -a session.log; exit 1; }
grep -qE "(--output|tee name=)" pipeline.py \
  && echo "[MANDATORY-OK] output recording present" | tee -a session.log \
  || { echo "[MANDATORY-FAIL] --output/tee recording absent — do NOT emit DONE" | tee -a session.log; exit 1; }
echo "[MANDATORY-ALL-OK] All cascaded checks passed" | tee -a session.log
```

This check catches the three most common cascaded regressions:
- Missing `mode=secondary` (secondary inference stage not properly configured)
- Inline `gst-launch-1.0` in run script (agent wrote self-contained launcher instead of delegating)
- Missing `--output`/`tee` recording (agent omitted the output recording code path)

## setup.sh Template (MANDATORY)

> **CRITICAL**: `setup.sh` must be runnable standalone. A user must be able to `cd` into
> the session directory and run `./setup.sh` without manually activating any venv first.

```bash
#!/bin/bash
# Environment setup for <Model> <Category> Pipeline
# Generated by DX Agent-Driven Dev

set -e
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# --- 1. Python: system python with PyGObject (gi) ---
python3 -c "import gi; gi.require_version('Gst', '1.0')" 2>/dev/null \
    && echo "[OK] PyGObject available" \
    || echo "[WARN] PyGObject missing: sudo apt install python3-gi gir1.2-gstreamer-1.0"

# --- 2. Verify GStreamer plugin ---
gst-inspect-1.0 dxinfer >/dev/null 2>&1 && echo "[OK] dxinfer available" || {
    echo "[WARN] dxinfer not found. Install the DX-Stream 4.0 deb or see docs/source/docs/02_DX-STREAM_Installation.md (internal repository only)"
}

# --- 3. Download example models and videos (if not present) ---
DX_STREAM_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
MODEL_NAME="{MODEL}"
if [ ! -f "$DX_STREAM_ROOT/examples/assets/models/${MODEL_NAME}.dxnn" ]; then
    echo "[INFO] Downloading example models and videos"
    "$DX_STREAM_ROOT/examples/setup.sh" || echo "[WARN] Download failed. Download manually."
fi

echo "[INFO] Setup complete. Run: bash run.sh"
```

## run.sh Template (MANDATORY)

> **CRITICAL**: `run.sh` must include **real, working paths** — never `/path/to/` placeholders.

```bash
#!/bin/bash
# One-command pipeline launcher for <Model> <Category> Pipeline
# Generated by DX Agent-Driven Dev

set -e
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# --- Default paths ---
# Model (absolute path required by GStreamer)
DX_STREAM_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ASSETS="$DX_STREAM_ROOT/examples/assets"
DEFAULT_MODEL="${ASSETS}/models/{MODEL}.dxnn"
DEFAULT_VIDEO="${ASSETS}/videos/{VIDEO}"

MODEL="${1:-$DEFAULT_MODEL}"
VIDEO="${2:-$DEFAULT_VIDEO}"

if [ ! -f "$MODEL" ]; then
    echo "[ERROR] Model not found: $MODEL"
    echo "Usage: bash run.sh [model_path] [video_path]  (run ./setup.sh first)"
    exit 1
fi

echo "[INFO] Model: $MODEL"
echo "[INFO] Video: $VIDEO"
bash "$SCRIPT_DIR/run_{APP_NAME}.sh" "$VIDEO"
```
