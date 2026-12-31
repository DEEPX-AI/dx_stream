---
glob: "dx-agent-dev/**"
description: Rules for dx_stream pipeline scripts
---

# Contextual Rules: Stream Pipelines

These rules apply to generated pipeline sessions under `dx-agent-dev/`.

## Mandatory Rules

1. **No 3.x constructs**: Never use `dxpreprocess`, `dxpostprocess`, `dxrate`,
   `dxvnpuoverlay`, `preprocess-id`, `secondary-mode` or `function-name`. `dxinfer`
   does preprocess, inference and postprocess.

2. **inference-id**: Every `dxinfer` has a distinct `inference-id`. A secondary
   `dxinfer` (`mode=secondary`) uses `target-inference-id` to pick the primary's objects.

3. **Queue on branches**: Put a `queue` at the start of every `tee` and
   `dxoutputselector` branch. A straight chain needs no queue between dx elements.

4. **Rate limit (optional)**: To limit an RTSP/camera input, use
   `videorate max-rate=N drop-only=true` after the decoder, or `dxinfer interval=N`.

5. **model-path Absolute**: `dxinfer model-path` must be an absolute path or
   derived from `$SCRIPT_DIR`. Never hardcode relative paths.

6. **library-file-path**: a dxpp name (`libdxpp_det_rows.so`, looked up in
   `$DXPP_MODULE_PATH` then `/opt/deepx/stream/lib/dxpp`) or an absolute user .so path.

7. **Model Auto-Download**: Shell scripts check the model file and run
   `examples/setup.sh` (or tell the user) when it is missing.

8. **SCRIPT_DIR Resolution**: All scripts resolve paths relative to `SCRIPT_DIR`,
   not the working directory.

9. **DxTracker After Primary dxinfer**: `dxtracker` follows the primary `dxinfer`
   and comes before any secondary `dxinfer` and `dxosd`.

10. **DxMsgConv Before DxMsgBroker**: Broker pipelines chain
    `dxmsgconv ! dxmsgbroker`, never `dxinfer ! dxmsgbroker` directly.

## Style Rules

- Use `gst-launch-1.0` for shell script pipelines
- Use `\` line continuation for readability
- Indent element properties under the element name
- Comment non-obvious pipeline sections
