---
name: dx-agent-brainstorm
description: Brainstorm and plan before implementation
---

<!-- AUTO-GENERATED from .deepx/ — DO NOT EDIT DIRECTLY -->
<!-- Source: .deepx/skills/dx-agent-brainstorm/SKILL.md -->
<!-- Run: dx-agent-gen generate -->

# Skill: Brainstorm and Plan for dx_stream

> **RIGID skill — HARD-GATE: No code generation without an approved plan.**
> Do not write pipeline.py, run_*.sh, or any config file until the plan is approved.

## Purpose

Explore requirements, validate feasibility, and produce a concrete build plan before
generating any dx_stream GStreamer pipeline application.

## When to Use

Invoke this skill BEFORE any pipeline build task. This includes `/dx-agent-stream-build-pipeline`
and `/dx-agent-stream-build-mqtt-kafka`. Skip only if the user explicitly says "just build it".

---

## Phase 1: Context Check

Run these checks silently before asking the user anything:

```bash
# 1. Example models (MODELS in examples/setup.sh) and those already downloaded
grep -A12 '^MODELS=' examples/setup.sh; ls examples/assets/models/ 2>/dev/null

# 2. Existing sessions and example pipelines for reuse/reference
ls dx-agent-dev/ 2>/dev/null; bash examples/run_demo.sh --help 2>/dev/null | head -20

# 3. Verify GStreamer plugin registration
gst-inspect-1.0 dxinfer > /dev/null 2>&1 && echo "OK: dxinfer registered" || echo "WARN: dxinfer not found"
```

If the user's model is not an example model, it needs a `.dxnn` path from the user and
a postprocess: a dxpp library (`.deepx/toolsets/model-registry.md`) or a user .so.
If a similar pipeline already exists in `dx-agent-dev/` or `examples/run_demo.sh`, ask:
(a) explain existing, or (b) create new.

## Phase 2: Key Decisions (ask the user)

Ask 2-3 targeted questions covering:

| Decision | Options | Default |
|----------|---------|---------|
| **Pipeline category** | single-model, multi-model, cascaded, parallel, broker | single-model |
| **Model(s)** | Example models in `examples/setup.sh` (7) or a user `.dxnn` | ssd-mobilenetv2-lite_300x300 |
| **Input source** | video file, USB camera, RTSP stream | video file |
| **Output** | display, headless (fakesink), file, broker (MQTT/Kafka) | display |
| **Tracking** | yes / no | no |
| **ROI** | full frame / `dxinfer roi=x1,y1,x2,y2` | full frame |
| **Multi-stream** | yes / no (DxInputSelector+DxOutputSelector for shared inference, or independent sub-pipelines) | no |

Skip decisions that are already clear from the user's request.

## Phase 3: Build Plan

Produce a structured plan using this template:

```
## Build Plan: <app_name>

**Category:** <pipeline_category>
**Model:** <model_name> (<task>, <input_size>)
**Input:** <source_type>
**Output:** <sink_type>

### Files to Create

dx-agent-dev/<session_dir>/
├── session.json          # Session metadata
├── README.md             # Summary, quick start
├── pipeline.py           # Python pipeline application
├── run_<app>.sh          # Shell script with GStreamer pipeline
├── setup.sh              # Environment setup (model download, plugin check)
├── run.sh                # One-command launcher
├── session.log           # Actual command output (appended during build)
└── config/               # (if needed)
    └── broker_kafka.cfg         # (if broker; tracker/msgconv need no config file)

### Pipeline Pattern

<source> ! decodebin ! dxinfer model-path=<abs_path> library-file-path=<libdxpp_*.so>
  postprocess-params=<...> ! [dxtracker !] dxosd ! <sink>

### Pre-Flight Checklist

- [ ] GStreamer plugin registered: `gst-inspect-1.0 dxinfer`
- [ ] Model available: `examples/assets/models/<model>.dxnn` (`examples/setup.sh`)
- [ ] Postprocess .so exists: `/opt/deepx/stream/lib/dxpp/<lib>.so` (or the user .so)
- [ ] Input source accessible (file exists / USB connected / RTSP reachable)
```

Present the plan and wait for user approval. Do NOT proceed to code generation
until the user confirms or says "looks good" / "go ahead" / equivalent.

## Phase 4: Route to Build Skill

After approval, invoke the appropriate build skill:

| Pipeline type | Route to |
|---------------|----------|
| single-model, multi-model, cascaded, parallel | `/dx-agent-stream-build-pipeline` |
| broker (MQTT/Kafka) | `/dx-agent-stream-build-mqtt-kafka` |

Pass the approved plan context to the build skill.

---

## Anti-Patterns (DO NOT)

- Do NOT generate any .py, .sh, or .json files before plan approval
- Do NOT assume a pipeline category — always confirm with the user
- Do NOT skip the pre-flight checklist
- Do NOT reference dx_app, factory pattern, Python inference apps, or C++ code
- Do NOT use paths outside the dx_stream project root
- Do NOT hardcode `/dev/video0` — use `usb` or let the user specify
