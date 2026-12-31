# .deepx/ — dx_stream Agent-Driven Knowledge Base

> Self-contained knowledge base for AI-assisted development of dx_stream,
> a GStreamer-based video analytics framework for DEEPX NPU accelerators.

## Quick Start

```bash
# Validate a pipeline script
python3 .deepx/scripts/validate_app.py dx-agent-dev/<session_id>/run_<app>.sh

# Validate .deepx/ integrity
python3 .deepx/scripts/validate_framework.py

# Generate platform configs (suite-level dx-agent-gen)
dx-agent-gen generate    # single repo
bash ../../.deepx/tools/scripts/run_all.sh generate    # suite-wide (all 5 repos)
```

## Context Routing Table

Based on what the task involves, read **only** the matching rows:

| If the task mentions... | Read these files |
|---|---|
| **Pipeline, detection, classification** | `skills/dx-agent-stream-build-pipeline/SKILL.md`, `toolsets/dx-stream-elements.md` |
| **MQTT, Kafka, message broker** | `skills/dx-agent-stream-build-mqtt-kafka/SKILL.md`, `toolsets/dx-stream-elements.md` |
| **Multi-model, cascaded, parallel** | `skills/dx-agent-stream-build-pipeline/SKILL.md`, `toolsets/dx-stream-metadata.md` |
| **Model, download, registry** | `skills/dx-agent-stream-model-management/SKILL.md`, `toolsets/model-registry.md` |
| **Validation, testing** | `skills/dx-agent-stream-validate/SKILL.md`, `instructions/testing-patterns.md` |
| **Architecture, structure** | `instructions/architecture.md` |
| **Coding rules, conventions** | `instructions/coding-standards.md` |
| **GStreamer elements, properties** | `toolsets/dx-stream-elements.md` |
| **Metadata, pydxstream, dxs_object_t** | `toolsets/dx-stream-metadata.md` |
| **Orchestration, lifecycle** | `instructions/orchestration.md` |
| **Agent protocols, routing** | `instructions/agent-protocols.md` |
| **Brainstorm, plan, design** | `skills/dx-agent-brainstorm/SKILL.md` |
| **TDD, validation, incremental** | `skills/dx-agent-tdd/SKILL.md` |
| **Completion, verify, evidence** | `skills/dx-agent-verify/SKILL.md` |
| **ALWAYS read (every task)** | `memory/common_pitfalls.md`, `instructions/coding-standards.md` |

## Skills

| Command | Description |
|---------|-------------|
| `/dx-agent-stream-build-pipeline` | Build GStreamer pipeline app (5 categories: single-model, multi-model, cascaded, parallel, broker) |
| `/dx-agent-stream-build-mqtt-kafka` | Build MQTT/Kafka message broker pipeline app |
| `/dx-agent-stream-model-management` | Download, register, and configure .dxnn models |
| `/dx-agent-stream-validate` | Run pipeline validation checks |
| `/dx-agent-brainstorm` | Brainstorm and plan before any code generation (process skill) |
| `/dx-agent-tdd` | Test-driven development — validate each file immediately after creation (process skill) |
| `/dx-agent-verify` | Verify before claiming completion — evidence before assertions, mandatory artifacts enforcement (process skill) |

## Directory Structure

```
.deepx/
  README.md                              # This file — master index
  agents/
    dx-stream-builder.md                 # Master router agent
    dx-pipeline-builder.md               # Pipeline construction specialist
    dx-model-manager.md                  # Model operations agent
    dx-validator.md                      # Pipeline and framework validation agent
  instructions/
    architecture.md                      # dx_stream v2.3.0 architecture overview
    coding-standards.md                  # Pipeline composition rules & conventions
    gstreamer-pipeline.md                # Current element reference + pipeline patterns
    testing-patterns.md                  # GStreamer debug & test patterns
    agent-protocols.md                   # 11 inter-agent protocols
    orchestration.md                     # 5-phase pipeline lifecycle
  skills/
    dx-agent-stream-build-pipeline/
      SKILL.md                           # Full pipeline build skill
    dx-agent-stream-build-mqtt-kafka/
      SKILL.md                           # Broker integration skill
    dx-agent-stream-model-management/
      SKILL.md                           # Model management skill
    dx-agent-stream-validate/
      SKILL.md                           # Pipeline validation skill
    dx-agent-brainstorm/
      SKILL.md                           # Process skill
    dx-agent-tdd/
      SKILL.md                           # Process skill
    dx-agent-verify/
      SKILL.md                           # Process skill
  toolsets/
    dx-stream-elements.md                # Current element property reference
    dx-stream-metadata.md                # pydxstream / C metadata API reference
    dx-engine-api.md                     # DX-RT inference engine reference
    model-registry.md                    # example models + dxpp library map
  memory/
    MEMORY.md                            # Memory index
    common_pitfalls.md                   # 10 known pitfalls [DX_STREAM] + [UNIVERSAL]
    pipeline_optimization.md             # Performance optimization patterns
    platform_api.md                      # DX-RT platform API reference
  knowledge/
    knowledge_base.yaml                  # Best practices, instructions, recipes (YAML)
  prompts/
    new-stream-pipeline.md               # Prompt template: new pipeline app
    new-mqtt-kafka-app.md                # Prompt template: new broker app
    orchestrated-build.md                # Prompt template: orchestrated multi-step build
  contextual-rules/
    stream-pipelines.md                  # Rules for pipeline development context
    postprocess.md                       # Rules for postprocess library context
    tests.md                             # Rules for test development context
  scripts/
    validate_app.py                      # Pipeline app validator (11 checks)
    validate_framework.py                # .deepx/ integrity checker (8 categories)
  templates/
    en/                                  # English `.tmpl` files (processed by dx-agent-gen)
    ko/                                  # Korean `.tmpl` files (processed by dx-agent-gen)
```

> Platform file generation is handled by the suite-level **`dx-agent-gen`** CLI
> located in the suite-root `tools/` directory (run `dx-agent-gen --help` for usage).

## Supported Tools

This knowledge base supports five AI coding tools:

- **Claude Code** — `CLAUDE.md` + `.claude/agents/`, `.claude/skills/`
- **GitHub Copilot** — `.github/copilot-instructions.md` + `.github/agents/`, `.github/skills/`
- **Cursor** — `.cursor/rules/*.mdc`
- **OpenCode** — `AGENTS.md` + `.opencode/agents/`, `opencode.json`
- **Codex CLI** — `AGENTS.md` + `.codex/skills/dx-codex-identity/SKILL.md` (auto identity), plus direct reads of `.deepx/skills/*/SKILL.md`

## Supported GStreamer Elements

| Element | Category | Purpose |
|---------|----------|---------|
| `DxInfer` | Inference | Preprocess, run .dxnn inference (DX-RT or VNPU), postprocess (dxpp library) |
| `DxTracker` | Analysis | Multi-object tracking (OC-SORT, persistent IDs) |
| `DxOsd` | Display | Draw bounding boxes, labels, masks, keypoints |
| `DxGather` | Routing | N-to-1 metadata merge for parallel `tee` branches |
| `DxInputSelector` | Routing | N-to-1 input (multi-stream, shared inference) |
| `DxOutputSelector` | Routing | 1-to-N output demux (multi-stream) |
| `DxMsgConv` | Messaging | Serialize object metadata to JSON (or a user format) |
| `DxMsgBroker` | Messaging | Publish messages to Kafka or MQTT |
| `DxScale` | Transform | Resize video frames |
| `DxConvert` | Transform | Color space conversion |
| `DxVnpuDec` | Optional Codec | DX-H1 V-NPU H.264/H.265 hardware decode (VNPU builds) |
| `DxVnpuEnc` | Optional Codec | DX-H1 V-NPU H.264/H.265 hardware encode (VNPU builds) |

Removed in 4.0: `dxpreprocess`, `dxpostprocess` (merged into `dxinfer`), `dxrate`
(use `videorate max-rate=N drop-only=true`), `dxvnpuoverlay`. `dxvnpudec`/`dxvnpuenc`
are built when `libdxvnpu` is found (meson option `-Dvnpu`, `docs/source/docs/02_DX-STREAM_Installation.md`, internal repository only). The
element surface is defined by `toolsets/dx-stream-elements.md`, `docs/source/docs/Elements/` (internal repository only) and
runtime `gst-inspect-1.0`.

## 5 Pipeline Categories

| Category | Pattern | Key Elements |
|----------|---------|-------------|
| **Single-model** | `src ! decodebin ! dxinfer ! dxosd ! sink` | dxinfer + OSD |
| **Multi-model** | Chain `dxinfer` stages with distinct `inference-id`s | Multiple inference |
| **Cascaded** | `dxinfer ! dxtracker ! dxinfer mode=secondary target-inference-id=1` (parallel: `tee` … `dxgather`) | Secondary mode |
| **Parallel** | `dxinputselector ! shared dxinfer ! dxoutputselector` | Multi-stream |
| **Broker** | `dxinfer ! dxmsgconv ! dxmsgbroker` | MQTT/Kafka publish |

## Critical Conventions

1. **No 3.x constructs**: no `dxpreprocess`, `dxpostprocess`, `dxrate`, `preprocess-id`, `secondary-mode`, `function-name`
2. **Queue on branches**: `queue` at the start of every `tee` / `dxoutputselector` branch
3. **Rate limit (optional)**: `videorate max-rate=N drop-only=true` or `dxinfer interval=N`
4. **Paths**: `model-path` absolute; `library-file-path` a dxpp name or an absolute user .so
5. **DxMsgConv before DxMsgBroker**: Always serialize before publishing
6. **DxTracker after the primary dxinfer**: before any secondary `dxinfer` and `dxosd`
7. **Model auto-download**: Shell scripts check the model and run `examples/setup.sh`
8. **Headless check**: Test `$DISPLAY` before using video sinks

## Example Models (7)

| Task | Model | dxpp library |
|------|-------|--------------|
| Object Detection | ssd-mobilenetv2-lite_300x300 | `libdxpp_det_rows.so` (`labels=voc`) |
| Face Detection | ulfgfd-rfb_240x320 | `libdxpp_det_rows.so` |
| Pose Estimation | centerpose_repvgg-a0_416x416 | `libdxpp_pose_center.so` |
| Instance Segmentation | yolact_regnet-x800mf_512x512 | `libdxpp_inst_proto.so` (`labels=coco`) |
| Semantic Segmentation | deeplabv3plus_mobilenetv2_512x512 | `libdxpp_seg_map.so` |
| Depth | fastdepth_224x224 | `libdxpp_depth_map.so` |
| Classification | mobilenetv1_224x224 | `libdxpp_cls_topk.so` (`labels=imagenet`) |

Other models need a user postprocess .so (`dxpp_postproc_entry`). See `toolsets/model-registry.md`.

## Hardware

| Architecture | Value |
|---|---|
| DX-M1 | `dx_m1` |

## Validation

```bash
# Validate a pipeline script (static + property checks)
python3 .deepx/scripts/validate_app.py <script.sh>

# Validate with smoke test (requires NPU)
python3 .deepx/scripts/validate_app.py <script.sh> --smoke-test

# Validate .deepx/ integrity
python3 .deepx/scripts/validate_framework.py

# Generate platform configs (single repo or suite-wide)
dx-agent-gen generate
bash ../../.deepx/tools/scripts/run_all.sh generate
```

## Memory

Persistent knowledge in `memory/`. Read at task start, update when learning new
patterns or discovering pitfalls. See `memory/MEMORY.md` for the memory index.

## CI Drift Gate

This repo is checked by the `subrepo-gate` CI job (`.github/workflows/dx-agent-dev-subrepo-gate-{ghes,cloud}.yml`). What it runs, how to reproduce it locally and how to fix a red gate: `docs/ci-subrepo-gate.md` (internal repository only).
