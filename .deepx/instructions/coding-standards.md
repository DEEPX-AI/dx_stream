# dx_stream Coding Standards

## Pipeline Composition Rules

### 1. Inference-ID Matching

Preprocessing and postprocessing are inside `dxinfer` (no `dxpreprocess`/`dxpostprocess`
in 4.0). Give each `dxinfer` a distinct `inference-id`; a secondary `dxinfer`
names its input objects with `target-inference-id`.

```bash
# CORRECT
dxinfer inference-id=1 model-path=... library-file-path=libdxpp_det_rows.so ! dxtracker ! \
dxinfer mode=secondary inference-id=2 target-inference-id=1 model-path=... \
    library-file-path=libdxpp_cls_topk.so ! dxosd ...

# WRONG — target-inference-id points to no primary dxinfer
dxinfer inference-id=1 ... ! dxinfer mode=secondary target-inference-id=5 ...
```

### 2. Queue Elements

A plain chain (`dxinfer ! dxtracker ! dxosd`) needs no queue. Put a `queue` at the start
of each `dxoutputselector` src pad branch and each `tee` branch; without it one branch
can block the others.

```bash
dxoutputselector name=out  out.src_0 ! queue ! dxosd ! ...  out.src_1 ! queue ! dxosd ! ...
```

### 3. Frame Rate for Variable-Rate Sources

`dxrate` was removed. Limit the rate after the decoder only when needed:

```bash
rtspsrc location=rtsp://... ! decodebin ! videorate max-rate=30 drop-only=true ! dxinfer ...
```

### 4. Model Path Must Be Absolute

`dxinfer model-path` must be an absolute path. Never hardcode relative paths in committed
scripts — use `$DX_STREAM_ROOT/examples/assets/models/<model>.dxnn` (where
`DX_STREAM_ROOT` is the dx_stream project root).

### 5. Postprocess Library

`dxinfer library-file-path` takes a dxpp library name (`libdxpp_det_rows.so`, looked up in
`DXPP_MODULE_PATH`, then `/opt/deepx/stream/lib/dxpp`) or an absolute path to a user .so.

## Custom Postprocess Libraries

A user postprocess .so exports `dxpp_postproc_entry()` (`dxpp/dxpp_postproc.h`; C ABI).
Sample: `subprojects/dxpp/examples/custom_postprocess/custom_postprocess.c`. Rules and
types: `docs/source/docs/04_Writing_Your_Own_Application.md` (internal repository only). There is no `PostProcess(...)` function and no `function-name`.

```bash
gcc -shared -fPIC -fvisibility=hidden -I/opt/deepx/stream/include \
    my_postprocess.c -o libmy_postprocess.so
```

## Python Pipeline Scripts

### Structure

```python
#!/usr/bin/env python3
"""<description> pipeline for dx_stream."""

import argparse
import logging
import sys

import gi
gi.require_version('Gst', '1.0')
from gi.repository import Gst, GLib

logger = logging.getLogger(__name__)


def parse_args():
    parser = argparse.ArgumentParser(description='<pipeline description>')
    parser.add_argument('--input', required=True, help='Input video path or URI')
    parser.add_argument('--model', required=True, help='Path to .dxnn model file')
    parser.add_argument('--postprocess-lib', required=True, help='dxpp library name or absolute .so path')
    parser.add_argument('--headless', action='store_true', help='Run without display')
    return parser.parse_args()


def main():
    args = parse_args()
    Gst.init(None)

    pipeline_str = build_pipeline_string(args)
    pipeline = Gst.parse_launch(pipeline_str)

    # Set up bus message handling
    bus = pipeline.get_bus()
    bus.add_signal_watch()
    bus.connect('message', on_bus_message)

    pipeline.set_state(Gst.State.PLAYING)

    loop = GLib.MainLoop()
    try:
        loop.run()
    except KeyboardInterrupt:
        pass
    finally:
        pipeline.set_state(Gst.State.NULL)


if __name__ == '__main__':
    logging.basicConfig(level=logging.INFO)
    main()
```

### Logging

Always use Python `logging` module, never `print()` for status messages:

```python
logger = logging.getLogger(__name__)
logger.info("Pipeline started: %s", pipeline_desc)
logger.error("Model not found: %s", model_path)
```

## Shell Script Wrappers (run_*.sh)

### Standard Template

```bash
#!/bin/bash

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DX_STREAM_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

# Model auto-download
MODEL_NAME="<model>.dxnn"
MODEL_PATH="$DX_STREAM_ROOT/examples/assets/models/$MODEL_NAME"
if [ ! -f "$MODEL_PATH" ]; then
    echo "[INFO] $MODEL_NAME not found. Downloading..."
    "$DX_STREAM_ROOT/examples/setup.sh"
    if [ ! -f "$MODEL_PATH" ]; then
        echo "[ERROR] Failed to download $MODEL_NAME"
        exit 1
    fi
fi

# Pipeline execution
gst-launch-1.0 filesrc location="$INPUT_VIDEO" ! decodebin ! \
    dxinfer model-path="$MODEL_PATH" library-file-path=libdxpp_det_rows.so ! \
    dxtracker ! dxosd ! videoconvert ! fpsdisplaysink sync=false
```

### Rules for Shell Scripts

1. Always resolve `SCRIPT_DIR` and `DX_STREAM_ROOT` relative to the script location
2. Always include model auto-download logic
3. Handle Ubuntu 18.04 video sink fallback when needed
4. Use `set -e` for strict error handling in production scripts
5. Quote all paths containing variables

## Convention Checklist

Before submitting any pipeline code, verify:

- [ ] **No 3.x constructs**: no `dxpreprocess`, `dxpostprocess`, `dxrate`, `dxvnpuoverlay`, `preprocess-id`, `secondary-mode`, `function-name`
- [ ] **ID Matching**: distinct `inference-id`; secondary `target-inference-id` matches a primary
- [ ] **Queue Placement**: queue at the start of each `dxoutputselector`/`tee` branch
- [ ] **Absolute Paths**: model-path and library-file-path are absolute
- [ ] **Model Download**: Shell scripts include auto-download logic
- [ ] **Rate limit**: `videorate max-rate=N drop-only=true` where needed (no `dxrate`)
- [ ] **dxtracker Placement**: after the primary `dxinfer`, before `dxosd`
- [ ] **Headless Check**: DISPLAY environment variable checked before video sink creation
