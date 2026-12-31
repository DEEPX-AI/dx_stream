---
name: dx-agent-tdd
description: Test-driven development for dx_stream
---

<!-- AUTO-GENERATED from .deepx/ — DO NOT EDIT DIRECTLY -->
<!-- Source: .deepx/skills/dx-agent-tdd/SKILL.md -->
<!-- Run: dx-agent-gen generate -->

# Skill: Test-Driven Development for dx_stream

> **RIGID skill — Iron Law: No code without a validation check first.**
> Every file you create must be validated immediately. Never batch validations.

## Purpose

Apply a Red-Green-Verify cycle to dx_stream pipeline development. Write the validation
expectation first, create the file, then verify it passes — for every single artifact.

## When to Use

Active during any pipeline build (`/dx-agent-stream-build-pipeline`, `/dx-agent-stream-build-mqtt-kafka`).
This skill runs alongside the build skill, not instead of it.

---

## The Cycle: Red → Green → Verify

1. **Red:** State what the next file must satisfy (e.g., "pipeline.py must parse without errors")
2. **Green:** Write the file
3. **Verify:** Run the validation check. If it fails, fix immediately before moving on.

Never create the next file until the current file passes its check.

## Validation Order

Validate files in this exact order as they are created:

| # | File | Validation Command | Pass Criteria |
|---|------|--------------------|---------------|
| 1 | `pipeline.py` | `python3 -m py_compile pipeline.py` | Exit code 0 |
| 2 | `pipeline.py` | `python3 pipeline.py --help` | Prints usage, exit code 0 |
| 3 | `run_*.sh` | `bash -n run_*.sh` | Exit code 0 (syntax OK) |
| 4 | `config/*.json` | `python3 -c "import json; json.load(open('<file>'))"` | No JSONDecodeError |
| 5 | `session.json` | `python3 -c "import json; json.load(open('session.json'))"` | No JSONDecodeError |
| 6 | `README.md` | `test -f README.md` | File exists |

Run each check from the session directory (e.g., `dx-agent-dev/<session>/`).

## Pipeline-Specific Checks

After all files pass basic validation, run these pipeline-level checks:

### 1. No 3.x Constructs, inference-id Unique

`dxpreprocess`, `dxpostprocess`, `dxrate`, `preprocess-id`, `secondary-mode` and
`function-name` do not exist in 4.0. Every `dxinfer` has a distinct `inference-id`.

```bash
grep -nE 'dxpreprocess|dxpostprocess|dxrate|dxvnpuoverlay|preprocess-id|secondary-mode|function-name' run_*.sh
# No output = PASS
grep -oP 'dxinfer[^!]*inference-id=\K\d+' run_*.sh | sort | uniq -d
# No output = PASS
```

### 2. Queue Placement

Each `tee` and `dxoutputselector` branch starts with a `queue`.
A straight `dxinfer ! dxtracker ! dxosd` chain needs no queue.

```bash
grep -oP '(dxinputselector|dxinfer|dxtracker|dxgather|dxosd|dxoutputselector|dxmsgconv|dxmsgbroker|tee|queue)' \
    run_*.sh | head -30
# Verify a queue follows every t. / out.src_N branch start
```

### 3. Absolute model-path

`DxInfer` `model-path` must be an absolute path (starts with `/` or `$`).

```bash
grep -oP 'model-path=\K\S+' run_*.sh
# Must start with / or $ — relative paths are errors
```

### 4. DxMsgConv Before DxMsgBroker (Broker Pipelines Only)

```bash
# In broker pipelines, dxmsgconv must appear before dxmsgbroker
grep -n 'dxmsgconv\|dxmsgbroker' run_*.sh
# dxmsgconv line number must be less than dxmsgbroker line number
```

### 5. Rate Limit for RTSP (Optional)

```bash
# A rate limit is optional; if used it must be videorate in drop-only mode
grep -n 'videorate' run_*.sh | grep -v 'drop-only=true'
# No output = PASS
```

## Framework-Level Validation

After all file-level and pipeline-level checks pass, run the framework validator:

```bash
python3 .deepx/scripts/validate_app.py run_<app>.sh
```

This checks the v4 element, property and id rules of the pipeline script. Fix any reported issues before
claiming completion.

## Checklist Summary

Use this as a TodoWrite checklist during builds:

```
- [ ] pipeline.py: py_compile passes
- [ ] pipeline.py: --help prints usage
- [ ] run_*.sh: bash -n syntax OK
- [ ] config/*.json: JSON parse OK
- [ ] session.json: JSON parse OK
- [ ] README.md: exists
- [ ] No 3.x constructs; inference-id unique
- [ ] Queue placement: queue on every tee/dxoutputselector branch
- [ ] model-path: absolute paths only
- [ ] DxMsgConv before DxMsgBroker (broker only)
- [ ] videorate drop-only=true if rate-limited (RTSP only)
- [ ] Framework validation: validate_app.py passes
```

---

## Anti-Patterns (DO NOT)

- Do NOT create multiple files before validating the first one
- Do NOT skip pipeline-specific checks — they catch the most common runtime failures
- Do NOT treat validation as optional cleanup — it is the core development loop
- Do NOT reference dx_app, factory pattern, 4-variant files, or parent project structure
- Do NOT defer validation to "after everything is done" — validate per-file, immediately
