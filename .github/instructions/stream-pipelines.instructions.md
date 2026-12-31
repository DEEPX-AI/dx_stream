---
applyTo: "dx-agent-dev/**"
---

# Pipeline — Contextual Instructions

Working on dx_stream GStreamer pipeline code.

## Required Context
- `.deepx/skills/dx-agent-stream-build-pipeline/SKILL.md`
- `.deepx/toolsets/dx-stream-elements.md`
- `.deepx/memory/common_pitfalls.md`

## Rules
- No 3.x elements/properties: `dxpreprocess`, `dxpostprocess`, `dxrate`, `dxvnpuoverlay`, `preprocess-id`, `secondary-mode`, `function-name` are removed in 4.0; `dxinfer` does pre/infer/post
- Distinct `inference-id` per `dxinfer`; secondary uses `mode=secondary target-inference-id=N`
- `queue` at the start of every `tee` / `dxoutputselector` branch
- Rate limit with `videorate max-rate=N drop-only=true` or `dxinfer interval=N`
- `dxinfer model-path` absolute (or from `$SCRIPT_DIR`); `library-file-path` is a dxpp name or absolute .so path
- `dxtracker` after the primary `dxinfer`; `dxmsgconv` before `dxmsgbroker`
