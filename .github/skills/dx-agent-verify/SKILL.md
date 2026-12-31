---
name: dx-agent-verify
description: Verify work before claiming done
---

<!-- AUTO-GENERATED from .deepx/ — DO NOT EDIT DIRECTLY -->
<!-- Source: .deepx/skills/dx-agent-verify/SKILL.md -->
<!-- Run: dx-agent-gen generate -->

# Skill: Verify Before Completion for dx_stream

> **RIGID skill — Iron Law: No completion claims without fresh evidence.**
> Run every check below and confirm output BEFORE saying "done", "complete", or equivalent.

## Purpose

Prevent false completion claims. Before marking any dx_stream pipeline build as done,
execute the full verification gate and produce a completion report with evidence.

## When to Use

Invoke this skill when you are about to claim a pipeline build is complete,
a bug is fixed, or a modification is finished. This applies to all dx_stream work.

---

## Gate Function (5 Steps)

Execute in order. If ANY step fails, stop and fix before proceeding.

### Step 1: File Existence

```bash
SD="dx-agent-dev/<session_name>"
for f in pipeline.py session.json README.md setup.sh run.sh session.log; do
    test -f "$SD/$f" && echo "OK: $f" || echo "FAIL: $f missing"
done
test -f "$SD"/run_*.sh && echo "OK: run_*.sh" || echo "FAIL: run_*.sh missing"
# Broker pipelines only:
# test -f "$SD/config/broker_"*.cfg
```

### Step 2: Syntax Validation

```bash
python3 -m py_compile "$SD/pipeline.py"               # Python syntax
bash -n "$SD"/run_*.sh                                  # Shell syntax
for f in "$SD"/*.json "$SD"/config/*.json; do           # JSON syntax
    [ -f "$f" ] && python3 -c "import json; json.load(open('$f'))" \
        && echo "OK: $f" || echo "FAIL: $f"
done
```

### Step 3: Pipeline Parse Test

```bash
python3 "$SD/pipeline.py" --help    # Must print usage and exit 0
```

If `--help` fails, the pipeline has import errors or broken argument parsing.

### Step 4: Property Validation

```bash
SCRIPT="$SD/run_"*.sh

# No 3.x elements/properties (removed in 4.0)
grep -nE 'dxpreprocess|dxpostprocess|dxrate|dxvnpuoverlay|preprocess-id|secondary-mode|function-name' "$SCRIPT" \
    && echo "FAIL: 3.x construct" || echo "OK: no 3.x constructs"

# inference-id unique per dxinfer
DUP=$(grep -oP 'dxinfer[^!]*inference-id=\K\d+' "$SCRIPT" | sort | uniq -d)
[ -z "$DUP" ] && echo "OK: inference-id unique" || echo "FAIL: duplicate inference-id $DUP"

# Element order + queue on tee/dxoutputselector branches (or run validate_app.py)
grep -oP '(dxinputselector|dxinfer|dxtracker|dxgather|dxosd|dxoutputselector|dxmsgconv|dxmsgbroker|tee|queue)' \
    "$SCRIPT" | tr '\n' ' '; echo ""

# Absolute model-path (must start with / or $)
for mp in $(grep -oP 'model-path=\K\S+' "$SCRIPT"); do
    case "$mp" in /*|'$'*) echo "OK: $mp" ;; *) echo "FAIL: relative $mp" ;; esac
done

# Broker only: DxMsgConv before DxMsgBroker
if grep -q 'dxmsgbroker' "$SCRIPT"; then
    CL=$(grep -n 'dxmsgconv' "$SCRIPT" | head -1 | cut -d: -f1)
    BL=$(grep -n 'dxmsgbroker' "$SCRIPT" | head -1 | cut -d: -f1)
    [ "$CL" -lt "$BL" ] 2>/dev/null && echo "OK: conv<broker" || echo "FAIL: conv must precede broker"
fi

# RTSP only: rate limit is optional (videorate max-rate=N drop-only=true)
if grep -q 'rtsp://' "$SCRIPT"; then
    grep -q 'videorate' "$SCRIPT" && echo "OK: videorate" || echo "INFO: RTSP without videorate"
fi
```

### Step 5: Environment & Framework

```bash
gst-inspect-1.0 dxinfer > /dev/null 2>&1 \
    && echo "OK: dxinfer registered" \
    || echo "WARN: dxinfer not registered (install dx-stream; see docs/source/docs/02_DX-STREAM_Installation.md, internal repository only)"

python3 .deepx/scripts/validate_app.py $SCRIPT 2>/dev/null \
    && echo "OK: framework validation" \
    || echo "INFO: framework validator unavailable or reported issues"
```

---

### Step 6: Portability / Self-Contained Verification (HARD GATE)

The pipeline app dir MUST run when **copied OUTSIDE the suite** (only the DEEPX runtime is
external). Copy it to a temp dir outside the suite and re-check:

```bash
APP="<app_dir>"; TMP="$(mktemp -d /tmp/dx_portable.XXXXXX)"
rsync -a --exclude venv --exclude __pycache__ --exclude output "$APP"/ "$TMP/app/"; cd "$TMP/app"
find . -type l | while read -r l; do t=$(readlink -f "$l"); case "$t" in "$PWD"/*) ;; *) echo "FAIL escaping-symlink: $l -> $t";; esac; done
grep -rn "dx-agent-dev-showcase/\|/dx-all-suite/" --include='*.py' --include='*.sh' . | grep -v '/sample/' \
  && echo "FAIL: source reference" || echo "OK: no source refs"
cd - >/dev/null; rm -rf "$TMP"
```
**FAIL** if a symlink escapes the app, or a `dx-agent-dev-showcase/`/suite **code** reference
exists (the model-path must resolve via `$SUITE_ROOT` auto-detect, NOT a hardcoded suite path;
input `/sample/` media is allowed). See the suite-level **Self-Contained & Portable** gate.

## Completion Report Template

After ALL checks pass, produce this report:

```
## Completion Report: <app_name>

**Session:** dx-agent-dev/<session_dir>/
**Category:** <pipeline_category>  |  **Model:** <model_name>

### Files
- [x] pipeline.py — py_compile OK, --help OK
- [x] run_<app>.sh — bash -n OK
- [x] session.json — JSON OK
- [x] README.md — exists
- [x] setup.sh — bash -n OK
- [x] run.sh — bash -n OK
- [x] session.log — exists, non-empty, contains actual command output
- [x] config/ — JSON OK (if applicable)

### Pipeline Checks
- [x] No 3.x elements/properties
- [x] inference-id unique, target-inference-id matches
- [x] Queue on tee/dxoutputselector branches
- [x] model-path absolute
- [x] DxMsgConv before DxMsgBroker (broker only)
- [x] videorate drop-only after RTSP (optional, RTSP only)

### Environment
- [x] dxinfer plugin registered
- [x] Framework validation passed

### How to Run
<exact command from README.md>
```

Only after producing this report with all items checked may you claim completion.

---

## Session Log Rules

The `session.log` file MUST contain **actual command execution output**, not a
hand-crafted summary. Verify by checking:

```bash
# Must exist and be non-empty
[ -s "$SD/session.log" ] && echo "OK: session.log non-empty" || echo "FAIL: session.log missing or empty"

# Must contain at least one timestamped command line (HH:MM:SS $ ...)
grep -qP '^\d{2}:\d{2}:\d{2} \$' "$SD/session.log" \
    && echo "OK: contains timestamped commands" \
    || echo "WARN: no timestamped command output found"
```

If `session.log` is missing or contains only a hand-written summary, go back and
re-capture actual command output before claiming completion.

---

## Anti-Patterns (DO NOT)

- Do NOT claim "done" without running the gate function first
- Do NOT skip property validation — a wrong target-inference-id silently skips secondary inference
- Do NOT substitute "I verified mentally" for actual command output
- Do NOT reference dx_app, C++ apps, factory pattern, or parent project paths
- Do NOT produce a report with unchecked items — every box must have evidence
- Do NOT treat warnings as failures — only FAIL items block completion
