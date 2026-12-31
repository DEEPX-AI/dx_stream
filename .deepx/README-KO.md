# .deepx/ — dx_stream Agent-Driven 지식 베이스

> DEEPX NPU 가속기를 위한 GStreamer 기반 비디오 분석 프레임워크인 dx_stream의
> dx-agent-dev 개발을 위한 자체 완결형 지식 베이스.

## Quick Start

```bash
# 파이프라인 스크립트 검증
python3 .deepx/scripts/validate_app.py dx-agent-dev/<session_id>/run_<app>.sh

# .deepx/ 무결성 검증
python3 .deepx/scripts/validate_framework.py

# 플랫폼 config 생성 (suite-level dx-agent-gen)
dx-agent-gen generate    # 단일 repo
bash ../../.deepx/tools/scripts/run_all.sh generate    # suite 전체 (5개 repo 전부)
```

## Context Routing Table

작업이 포함하는 내용에 따라, **오직** 일치하는 행만 읽으십시오:

| 작업이 언급하는 경우... | 다음 파일을 읽으십시오 |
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
| **항상 읽기 (모든 작업)** | `memory/common_pitfalls.md`, `instructions/coding-standards.md` |

## Skills

| Command | 설명 |
|---------|-------------|
| `/dx-agent-stream-build-pipeline` | GStreamer 파이프라인 app 빌드 (5 카테고리: single-model, multi-model, cascaded, parallel, broker) |
| `/dx-agent-stream-build-mqtt-kafka` | MQTT/Kafka 메시지 broker 파이프라인 app 빌드 |
| `/dx-agent-stream-model-management` | .dxnn 모델 다운로드, 등록, 설정 |
| `/dx-agent-stream-validate` | 파이프라인 검증 체크 실행 |
| `/dx-agent-brainstorm` | 모든 코드 생성 이전에 브레인스토밍 및 계획 수립 (process skill) |
| `/dx-agent-tdd` | 테스트 주도 개발 — 생성 직후 각 파일 즉시 검증 (process skill) |
| `/dx-agent-verify` | 완료 주장 전 검증 — 단정 이전에 증거 제시, 필수 산출물 강제 (process skill) |

## 디렉토리 구조

```
.deepx/
  README.md                              # 이 파일 — 마스터 인덱스
  agents/
    dx-stream-builder.md                 # 마스터 라우터 agent
    dx-pipeline-builder.md               # 파이프라인 구성 전문가
    dx-model-manager.md                  # 모델 operation agent
    dx-validator.md                      # 파이프라인 및 프레임워크 검증 agent
  instructions/
    architecture.md                      # dx_stream v2.3.0 아키텍처 개요
    coding-standards.md                  # 파이프라인 구성 규칙 및 컨벤션
    gstreamer-pipeline.md                # 현재 element 레퍼런스 + 파이프라인 패턴
    testing-patterns.md                  # GStreamer 디버그 및 테스트 패턴
    agent-protocols.md                   # 11개 agent 간 프로토콜
    orchestration.md                     # 5-phase 파이프라인 라이프사이클
  skills/
    dx-agent-stream-build-pipeline/
      SKILL.md                           # 전체 파이프라인 빌드 skill
    dx-agent-stream-build-mqtt-kafka/
      SKILL.md                           # Broker 통합 skill
    dx-agent-stream-model-management/
      SKILL.md                           # 모델 관리 skill
    dx-agent-stream-validate/
      SKILL.md                           # 파이프라인 검증 skill
    dx-agent-brainstorm/
      SKILL.md                           # Process skill
    dx-agent-tdd/
      SKILL.md                           # Process skill
    dx-agent-verify/
      SKILL.md                           # Process skill
  toolsets/
    dx-stream-elements.md                # 현재 element property 레퍼런스
    dx-stream-metadata.md                # pydxstream / C metadata API 레퍼런스
    dx-engine-api.md                     # DX-RT inference engine 레퍼런스
    model-registry.md                    # 예제 모델 + dxpp 라이브러리 매핑
  memory/
    MEMORY.md                            # Memory 인덱스
    common_pitfalls.md                   # 알려진 10개 pitfall [DX_STREAM] + [UNIVERSAL]
    pipeline_optimization.md             # 성능 최적화 패턴
    platform_api.md                      # DX-RT 플랫폼 API 레퍼런스
  knowledge/
    knowledge_base.yaml                  # Best practice, instruction, recipe (YAML)
  prompts/
    new-stream-pipeline.md               # 프롬프트 템플릿: 새 파이프라인 app
    new-mqtt-kafka-app.md                # 프롬프트 템플릿: 새 broker app
    orchestrated-build.md                # 프롬프트 템플릿: orchestrated multi-step 빌드
  contextual-rules/
    stream-pipelines.md                  # 파이프라인 개발 컨텍스트 규칙
    postprocess.md                       # Postprocess 라이브러리 컨텍스트 규칙
    tests.md                             # 테스트 개발 컨텍스트 규칙
  scripts/
    validate_app.py                      # 파이프라인 app 검증기 (11개 체크)
    validate_framework.py                # .deepx/ 무결성 체커 (8 카테고리)
  templates/
    en/                                  # 영문 `.tmpl` 파일 (dx-agent-gen 처리)
    ko/                                  # 한국어 `.tmpl` 파일 (dx-agent-gen 처리)
```

> 플랫폼 파일 생성은 suite-root `tools/` 디렉토리에 위치한 suite-level **`dx-agent-gen`** CLI에서
> 처리됩니다 (사용법은 `dx-agent-gen --help` 실행).

## 지원 도구

이 지식 베이스는 다음 5개 AI 코딩 도구를 지원합니다:

- **Claude Code** — `CLAUDE.md` + `.claude/agents/`, `.claude/skills/`
- **GitHub Copilot** — `.github/copilot-instructions.md` + `.github/agents/`, `.github/skills/`
- **Cursor** — `.cursor/rules/*.mdc`
- **OpenCode** — `AGENTS.md` + `.opencode/agents/`, `opencode.json`
- **Codex CLI** — `AGENTS.md` + `.codex/skills/dx-codex-identity/SKILL.md` (자동 identity), 그리고 `.deepx/skills/*/SKILL.md` 직접 참조

## 지원되는 GStreamer 요소

| Element | Category | Purpose |
|---------|----------|---------|
| `DxInfer` | Inference | 전처리, .dxnn 추론(DX-RT 또는 VNPU), 후처리(dxpp 라이브러리) |
| `DxTracker` | Analysis | 다중 객체 추적 (OC-SORT, 영구 ID) |
| `DxOsd` | Display | bounding box, label, mask, keypoint 그리기 |
| `DxGather` | Routing | 병렬 `tee` branch 메타데이터 N:1 병합 |
| `DxInputSelector` | Routing | N:1 입력 (multi-stream, 공유 추론) |
| `DxOutputSelector` | Routing | 1:N 출력 분배 (multi-stream) |
| `DxMsgConv` | Messaging | 객체 메타데이터를 JSON(또는 사용자 형식)으로 직렬화 |
| `DxMsgBroker` | Messaging | Kafka 또는 MQTT로 발행 |
| `DxScale` | Transform | 프레임 resize |
| `DxConvert` | Transform | 색 공간 변환 |
| `DxVnpuDec` | 선택적 Codec | DX-H1 V-NPU H.264/H.265 hardware 디코딩 (VNPU 빌드) |
| `DxVnpuEnc` | 선택적 Codec | DX-H1 V-NPU H.264/H.265 hardware 인코딩 (VNPU 빌드) |

4.0에서 제거됨: `dxpreprocess`, `dxpostprocess` (`dxinfer`로 통합), `dxrate`
(`videorate max-rate=N drop-only=true` 사용), `dxvnpuoverlay`. `dxvnpudec`/`dxvnpuenc`는
`libdxvnpu`가 있으면 빌드된다 (meson 옵션 `-Dvnpu`, `docs/source/docs/02_DX-STREAM_Installation.md`, 내부 repository 전용). element 목록의 기준은
`toolsets/dx-stream-elements.md`, `docs/source/docs/Elements/` (내부 repository 전용), 실행 중 `gst-inspect-1.0`이다.

## 5 Pipeline Categories

| Category | Pattern | Key Elements |
|----------|---------|-------------|
| **Single-model** | `src ! decodebin ! dxinfer ! dxosd ! sink` | dxinfer + OSD |
| **Multi-model** | 서로 다른 `inference-id`로 `dxinfer` 단계 체인 | 다중 inference |
| **Cascaded** | `dxinfer ! dxtracker ! dxinfer mode=secondary target-inference-id=1` (병렬: `tee` … `dxgather`) | Secondary mode |
| **Parallel** | `dxinputselector ! 공유 dxinfer ! dxoutputselector` | Multi-stream |
| **Broker** | `dxinfer ! dxmsgconv ! dxmsgbroker` | MQTT/Kafka publish |

## 핵심 컨벤션

1. **3.x 구성 금지**: `dxpreprocess`, `dxpostprocess`, `dxrate`, `preprocess-id`, `secondary-mode`, `function-name` 사용 금지
2. **branch에 queue**: 모든 `tee` / `dxoutputselector` branch 시작에 `queue`
3. **Rate 제한 (선택)**: `videorate max-rate=N drop-only=true` 또는 `dxinfer interval=N`
4. **경로**: `model-path`는 절대 경로, `library-file-path`는 dxpp 이름 또는 사용자 .so 절대 경로
5. **DxMsgBroker 앞에 DxMsgConv**: 발행 전에 항상 직렬화
6. **DxTracker는 primary dxinfer 뒤**: secondary `dxinfer`와 `dxosd` 앞
7. **모델 자동 다운로드**: Shell 스크립트는 모델을 확인하고 `examples/setup.sh`를 실행
8. **Headless 확인**: video sink 사용 전 `$DISPLAY` 확인

## 예제 모델 (7개)

| Task | Model | dxpp library |
|------|-------|--------------|
| Object Detection | ssd-mobilenetv2-lite_300x300 | `libdxpp_det_rows.so` (`labels=voc`) |
| Face Detection | ulfgfd-rfb_240x320 | `libdxpp_det_rows.so` |
| Pose Estimation | centerpose_repvgg-a0_416x416 | `libdxpp_pose_center.so` |
| Instance Segmentation | yolact_regnet-x800mf_512x512 | `libdxpp_inst_proto.so` (`labels=coco`) |
| Semantic Segmentation | deeplabv3plus_mobilenetv2_512x512 | `libdxpp_seg_map.so` |
| Depth | fastdepth_224x224 | `libdxpp_depth_map.so` |
| Classification | mobilenetv1_224x224 | `libdxpp_cls_topk.so` (`labels=imagenet`) |

그 밖의 모델은 사용자 후처리 .so(`dxpp_postproc_entry`)가 필요하다. `toolsets/model-registry.md` 참고.

## 하드웨어

| 아키텍처 | 값 |
|---|---|
| DX-M1 | `dx_m1` |

## 검증

```bash
# 파이프라인 스크립트 검증 (static + property 체크)
python3 .deepx/scripts/validate_app.py <script.sh>

# Smoke test 포함 검증 (NPU 필요)
python3 .deepx/scripts/validate_app.py <script.sh> --smoke-test

# .deepx/ 무결성 검증
python3 .deepx/scripts/validate_framework.py

# 플랫폼 config 생성 (단일 repo 또는 suite 전체)
dx-agent-gen generate
bash ../../.deepx/tools/scripts/run_all.sh generate
```

## Memory

`memory/`에 지속 지식이 있습니다. 작업 시작 시 읽고, 새 패턴을 학습하거나
pitfall을 발견할 때 업데이트하십시오. Memory 인덱스는 `memory/MEMORY.md`를 참조하십시오.

## CI Drift Gate

이 repo는 `subrepo-gate` CI job(`.github/workflows/dx-agent-dev-subrepo-gate-{ghes,cloud}.yml`)으로 검사됩니다. 실행 내용, 로컬 재현, red일 때 수정 방법: `docs/ci-subrepo-gate-KO.md`(내부 repository 전용).
