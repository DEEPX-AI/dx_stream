#!/usr/bin/env python3
"""
dx_stream Pipeline Application Validator

Validates a dx_stream pipeline application for correctness, completeness,
and runtime readiness. Runs static analysis, property validation,
file-existence checks, and optional smoke tests.

Usage:
    python3 validate_app.py <script_path> [--smoke-test] [--model-dir DIR]

Exit codes:
    0  All checks passed
    1  Validation errors found
    2  Script or file not found
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from enum import Enum
from pathlib import Path
from typing import List, Optional, Tuple


# ---------------------------------------------------------------------------
# Constants
# ---------------------------------------------------------------------------

DX_ELEMENTS = [
    "dxinfer", "dxtracker", "dxosd", "dxgather", "dxinputselector",
    "dxoutputselector", "dxmsgconv", "dxmsgbroker", "dxscale", "dxconvert",
    "dxvnpudec", "dxvnpuenc",
]

# 3.x elements and properties removed in 4.0 (docs/source/docs/Elements/, internal repository only)
REMOVED_ELEMENTS = {
    "dxpreprocess": "preprocessing is inside dxinfer",
    "dxpostprocess": "use dxinfer library-file-path/postprocess-params",
    "dxrate": "use videorate max-rate=N drop-only=true",
    "dxvnpuoverlay": "use dxosd",
}
REMOVED_PROPS = {
    "preprocess-id": "use dxinfer inference-id/target-inference-id",
    "secondary-mode": "use dxinfer mode=secondary",
    "function-name": "use dxpp_postproc_entry() in the user .so",
    "inference-timeout": "the backend now detects a non-responding device",
}

POSTPROCESS_LIB_DIR = "/opt/deepx/stream/lib/dxpp"

# Example models downloaded by examples/setup.sh
KNOWN_MODELS = [
    "ssd-mobilenetv2-lite_300x300.dxnn", "ulfgfd-rfb_240x320.dxnn",
    "centerpose_repvgg-a0_416x416.dxnn", "yolact_regnet-x800mf_512x512.dxnn",
    "deeplabv3plus_mobilenetv2_512x512.dxnn", "fastdepth_224x224.dxnn",
    "mobilenetv1_224x224.dxnn",
]

# Model-to-postprocess mapping (examples/run_demo.sh)
POSTPROCESS_MAP = {
    "ssd-mobilenetv2-lite_300x300": "libdxpp_det_rows.so",
    "ulfgfd-rfb_240x320": "libdxpp_det_rows.so",
    "centerpose_repvgg-a0_416x416": "libdxpp_pose_center.so",
    "yolact_regnet-x800mf_512x512": "libdxpp_inst_proto.so",
    "deeplabv3plus_mobilenetv2_512x512": "libdxpp_seg_map.so",
    "fastdepth_224x224": "libdxpp_depth_map.so",
    "mobilenetv1_224x224": "libdxpp_cls_topk.so",
}


# ---------------------------------------------------------------------------
# Data types
# ---------------------------------------------------------------------------

class Severity(Enum):
    ERROR = "ERROR"
    WARNING = "WARNING"
    INFO = "INFO"


@dataclass
class Finding:
    severity: Severity
    check: str
    message: str
    line: Optional[int] = None

    def __str__(self):
        loc = f" (line {self.line})" if self.line else ""
        return f"[{self.severity.value}] {self.check}{loc}: {self.message}"


@dataclass
class ValidationResult:
    script_path: str
    findings: List[Finding] = field(default_factory=list)

    @property
    def errors(self) -> List[Finding]:
        return [f for f in self.findings if f.severity == Severity.ERROR]

    @property
    def warnings(self) -> List[Finding]:
        return [f for f in self.findings if f.severity == Severity.WARNING]

    @property
    def passed(self) -> bool:
        return len(self.errors) == 0

    def add(self, severity: Severity, check: str, message: str,
            line: Optional[int] = None):
        self.findings.append(Finding(severity, check, message, line))

    def summary(self) -> str:
        total = len(self.findings)
        errs = len(self.errors)
        warns = len(self.warnings)
        status = "PASS" if self.passed else "FAIL"
        return (
            f"\n{'=' * 60}\n"
            f"  Validation: {status}  |  "
            f"{errs} error(s), {warns} warning(s), {total} total finding(s)\n"
            f"  Script: {self.script_path}\n"
            f"{'=' * 60}"
        )


# ---------------------------------------------------------------------------
# Utility: extract pipeline string from script content
# ---------------------------------------------------------------------------

def extract_pipeline_strings(content: str) -> List[str]:
    """Extract gst-launch-1.0 pipeline strings from shell script content."""
    pipelines = []
    # Join backslash-continued lines (shell, and Python explicit continuation)
    content = re.sub(r'\\[ \t]*\r?\n[ \t]*', ' ', content)

    for match in re.finditer(r'gst-launch-1\.0\s+([^\n]*)', content):
        # Remove shell comments
        pipelines.append(re.sub(r'\s#.*', '', match.group(1)).strip())

    # pipeline = "a" "b" / ("a"\n "b") / "a" + "b": concatenate the literals
    lit = r'[rfbu]{0,2}(?:"[^"\n]*"|\'[^\'\n]*\')'
    py_pattern = re.compile(
        rf'(?:pipeline_str|pipeline|PIPELINE)\s*=\s*\(?\s*(?![rfbu]{{0,2}}("""|\'\'\'))'
        rf'({lit}(?:\s*\+?\s*{lit})*)'
    )
    for match in py_pattern.finditer(content):
        parts = re.findall(r'"([^"\n]*)"|\'([^\'\n]*)\'', match.group(2))
        pipelines.append(''.join(a or b for a, b in parts).strip())

    # Also extract f-string or multi-line string pipeline definitions
    fstr_pattern = re.compile(
        r'(?:pipeline_str|pipeline|PIPELINE)\s*=\s*f?"""(.+?)"""',
        re.DOTALL
    )
    for match in fstr_pattern.finditer(content):
        pipelines.append(match.group(1).strip())

    return pipelines


def extract_element_props(pipeline_str: str, element_name: str) -> List[dict]:
    """Extract properties for a named element from a pipeline string."""
    # Match element name followed by key=value pairs
    pattern = rf'{element_name}\s+((?:\S+=\S+\s*)*)'
    matches = re.findall(pattern, pipeline_str, re.IGNORECASE)
    results = []
    for match in matches:
        props = dict(re.findall(r'(\S+)=(\S+)', match))
        results.append(props)
    return results


# ---------------------------------------------------------------------------
# Check 1: Script Syntax
# ---------------------------------------------------------------------------

def check_syntax(script_path: str, result: ValidationResult):
    """Check script syntax (bash -n or python -m py_compile)."""
    ext = os.path.splitext(script_path)[1]

    if ext == ".sh" or script_path.endswith(".sh"):
        if not shutil.which("bash"):
            result.add(Severity.INFO, "syntax",
                       "bash not found, shell syntax check skipped")
            return
        proc = subprocess.run(
            ["bash", "-n", script_path],
            capture_output=True, text=True
        )
        if proc.returncode != 0:
            result.add(Severity.ERROR, "syntax",
                       f"Bash syntax error: {proc.stderr.strip()}")
        else:
            result.add(Severity.INFO, "syntax", "Shell syntax OK")

    elif ext == ".py":
        proc = subprocess.run(
            [sys.executable, "-m", "py_compile", script_path],
            capture_output=True, text=True
        )
        if proc.returncode != 0:
            result.add(Severity.ERROR, "syntax",
                       f"Python syntax error: {proc.stderr.strip()}")
        else:
            result.add(Severity.INFO, "syntax", "Python syntax OK")

    else:
        result.add(Severity.WARNING, "syntax",
                   f"Unknown script type: {ext}")


# ---------------------------------------------------------------------------
# Check 2: Removed 3.x constructs / Inference-ID Consistency
# ---------------------------------------------------------------------------

def check_id_matching(pipeline_str: str, result: ValidationResult):
    """Flag 3.x elements/properties and check secondary target-inference-id."""
    lower = pipeline_str.lower()
    for elem, hint in REMOVED_ELEMENTS.items():
        if re.search(rf'\b{elem}\b', lower):
            result.add(Severity.ERROR, "v3-removed",
                       f"{elem} was removed in 4.0 — {hint}")
    for prop, hint in REMOVED_PROPS.items():
        if prop + "=" in lower:
            result.add(Severity.ERROR, "v3-removed",
                       f"{prop} was removed in 4.0 — {hint}")

    infer_elems = extract_element_props(pipeline_str, "dxinfer")
    ids = [i.get("inference-id", "0") for i in infer_elems]
    if len(set(ids)) != len(ids):
        result.add(Severity.ERROR, "id-match",
                   f"dxinfer inference-id values are not unique: {ids}")
    primary_ids = {i.get("inference-id", "0") for i in infer_elems
                   if i.get("mode", "primary") == "primary"}
    for inf in infer_elems:
        if inf.get("mode") != "secondary":
            continue
        target = inf.get("target-inference-id")
        if target is None:
            result.add(Severity.WARNING, "id-match",
                       "secondary dxinfer has no target-inference-id")
        elif target not in primary_ids:
            result.add(Severity.ERROR, "id-match",
                       f"secondary dxinfer target-inference-id={target} has "
                       f"no primary dxinfer with that inference-id")

    if not result.errors:
        result.add(Severity.INFO, "id-match",
                   "No 3.x constructs; inference-id consistency OK")


# ---------------------------------------------------------------------------
# Check 3: Queue Placement
# ---------------------------------------------------------------------------

def check_queue_placement(pipeline_str: str, result: ValidationResult):
    """Each dxoutputselector src pad and tee branch should start with a queue."""
    violations = re.findall(r'(\w+\.(?:src_\d+)?)\s*!\s*(\S+)', pipeline_str)
    bad = [(pad, nxt) for pad, nxt in violations if nxt != "queue"]
    for pad, nxt in bad:
        result.add(Severity.WARNING, "queue-placement",
                   f"Branch {pad} goes to {nxt} without a queue")
    if not bad:
        result.add(Severity.INFO, "queue-placement",
                   "Queue placement OK")


# ---------------------------------------------------------------------------
# Check 4: Absolute Path Validation
# ---------------------------------------------------------------------------

def check_absolute_paths(pipeline_str: str, result: ValidationResult):
    """Check that model-path and library-file-path are absolute or variables."""
    infer_elems = extract_element_props(pipeline_str, "dxinfer")
    for inf in infer_elems:
        model_path = inf.get("model-path", "")
        if model_path:
            # Skip variable references ($VAR, ${VAR})
            if model_path.startswith("$"):
                result.add(Severity.INFO, "abs-path",
                           f"model-path uses variable: {model_path}")
            elif not os.path.isabs(model_path):
                result.add(Severity.ERROR, "abs-path",
                           f"dxinfer model-path is not absolute: {model_path}")

    # library-file-path may be a bare dxpp name (looked up in DXPP_MODULE_PATH,
    # then POSTPROCESS_LIB_DIR) or an absolute path; nothing to check here.


# ---------------------------------------------------------------------------
# Check 5: Model Path Validation
# ---------------------------------------------------------------------------

def check_model_paths(pipeline_str: str, content: str,
                      model_dir: Optional[str], result: ValidationResult):
    """Validate model paths against the known model list and filesystem."""
    # Extract model file references from content (both inline and variable)
    model_refs = re.findall(r'([\w.-]+\.dxnn)', content)
    if not model_refs:
        result.add(Severity.INFO, "model-path", "No .dxnn references found")
        return

    for model_name in set(model_refs):
        # Check against known model list
        if model_name not in KNOWN_MODELS:
            result.add(Severity.WARNING, "model-path",
                       f"Model '{model_name}' not one of the examples/setup.sh models")

        # Check filesystem existence if model_dir given
        if model_dir:
            model_file = os.path.join(model_dir, model_name)
            if not os.path.isfile(model_file):
                result.add(Severity.WARNING, "model-path",
                           f"Model file not found: {model_file}")

    # Check model-to-postprocess consistency
    infer_elems = extract_element_props(pipeline_str, "dxinfer")

    for inf in infer_elems:
        model_path = inf.get("model-path", "")
        if not model_path:
            continue

        # Extract model base name
        model_basename = os.path.basename(model_path).replace(".dxnn", "")
        # Handle variable substitution patterns
        model_basename = re.sub(r'\$\{?\w+\}?/?', '', model_basename)
        if not model_basename:
            continue

        expected_lib = POSTPROCESS_MAP.get(model_basename)
        if not expected_lib:
            continue

        lib_path = inf.get("library-file-path", "")
        if lib_path and expected_lib not in lib_path:
            result.add(Severity.WARNING, "model-postprocess",
                       f"Model '{model_basename}' expects "
                       f"'{expected_lib}' but library-file-path is "
                       f"'{os.path.basename(lib_path)}'")


# ---------------------------------------------------------------------------
# Check 6: Required Files
# ---------------------------------------------------------------------------

def check_required_files(script_path: str, content: str,
                         result: ValidationResult):
    """Check that referenced config files exist relative to the script."""
    script_dir = os.path.dirname(os.path.abspath(script_path))

    # Find config-file-path references
    config_refs = re.findall(r'config-file-path=(\S+)', content)
    for ref in config_refs:
        # Skip variable references
        if ref.startswith("$"):
            continue
        if not os.path.isabs(ref):
            ref = os.path.join(script_dir, ref)
        if not os.path.isfile(ref):
            result.add(Severity.WARNING, "required-files",
                       f"Config file not found: {ref}")

    # Find broker config references
    broker_configs = re.findall(r'config=(\S+)', content)
    for ref in broker_configs:
        if ref.startswith("$"):
            continue
        if not os.path.isabs(ref):
            ref = os.path.join(script_dir, ref)
        if not os.path.isfile(ref):
            result.add(Severity.WARNING, "required-files",
                       f"Broker config not found: {ref}")


# ---------------------------------------------------------------------------
# Check 7: RTSP-Specific Checks
# ---------------------------------------------------------------------------

def check_rtsp_patterns(pipeline_str: str, content: str,
                        result: ValidationResult):
    """Check RTSP-specific requirements (rate limit, selector pairing)."""
    has_rtsp = "rtsp://" in content.lower() or "rtspsrc" in content.lower()
    if not has_rtsp:
        return

    if "videorate" not in pipeline_str.lower():
        result.add(Severity.INFO, "rtsp",
                   "RTSP source without videorate — add "
                   "'videorate max-rate=N drop-only=true' if the camera "
                   "rate is higher than inference throughput")

    # Check for DxInputSelector/DxOutputSelector pairing
    has_input_sel = "dxinputselector" in pipeline_str.lower()
    has_output_sel = "dxoutputselector" in pipeline_str.lower()
    if has_input_sel and not has_output_sel:
        result.add(Severity.ERROR, "rtsp",
                   "DxInputSelector found without matching DxOutputSelector")
    if has_output_sel and not has_input_sel:
        result.add(Severity.ERROR, "rtsp",
                   "DxOutputSelector found without matching DxInputSelector")


# ---------------------------------------------------------------------------
# Check 8: Broker Pipeline Checks
# ---------------------------------------------------------------------------

def check_broker_patterns(pipeline_str: str, result: ValidationResult):
    """Check broker pipeline requirements (DxMsgConv before DxMsgBroker)."""
    has_broker = "dxmsgbroker" in pipeline_str.lower()
    if not has_broker:
        return

    has_msgconv = "dxmsgconv" in pipeline_str.lower()
    if not has_msgconv:
        result.add(Severity.ERROR, "broker",
                   "DxMsgBroker found without DxMsgConv — "
                   "metadata must be serialized before publishing")

    # Check ordering: DxMsgConv should appear before DxMsgBroker in pipeline
    parts = [p.strip().split()[0].lower() for p in pipeline_str.split("!")
             if p.strip()]
    conv_idx = None
    broker_idx = None
    for i, part in enumerate(parts):
        if part == "dxmsgconv" and conv_idx is None:
            conv_idx = i
        if part == "dxmsgbroker" and broker_idx is None:
            broker_idx = i

    if conv_idx is not None and broker_idx is not None:
        if conv_idx > broker_idx:
            result.add(Severity.ERROR, "broker",
                       "DxMsgConv must appear BEFORE DxMsgBroker in pipeline")

    # Check broker-name property
    broker_elems = extract_element_props(pipeline_str, "dxmsgbroker")
    for br in broker_elems:
        broker_name = br.get("broker-name", "")
        if broker_name and broker_name not in ("kafka", "mqtt"):
            result.add(Severity.ERROR, "broker",
                       f"Invalid broker-name: '{broker_name}' "
                       f"(must be 'kafka' or 'mqtt')")


# ---------------------------------------------------------------------------
# Check 9: Element Order Validation
# ---------------------------------------------------------------------------

def check_element_ordering(pipeline_str: str, result: ValidationResult):
    """Check for known invalid element orderings."""
    parts = [p.strip().split()[0].lower() for p in pipeline_str.split("!")
             if p.strip()]

    invalid_sequences = [
        ("dxinfer", "dxmsgbroker",
         "dxmsgbroker must follow dxmsgconv, not dxinfer directly"),
        ("dxtracker", "dxmsgbroker",
         "dxmsgbroker must follow dxmsgconv, not dxtracker directly"),
        ("dxosd", "dxtracker",
         "dxtracker must come before dxosd"),
    ]

    for i in range(len(parts) - 1):
        for bad_first, bad_second, msg in invalid_sequences:
            # Allow queue between them
            if parts[i] == bad_first:
                # Look ahead past queues
                j = i + 1
                while j < len(parts) and parts[j] == "queue":
                    j += 1
                if j < len(parts) and parts[j] == bad_second:
                    result.add(Severity.ERROR, "element-order", msg)


# ---------------------------------------------------------------------------
# Check 10: Headless Mode Check
# ---------------------------------------------------------------------------

def check_headless_support(content: str, result: ValidationResult):
    """Check if script handles headless mode (no DISPLAY)."""
    has_display_sink = any(
        sink in content.lower()
        for sink in ["fpsdisplaysink", "ximagesink", "xvimagesink",
                     "autovideosink", "glimagesink"]
    )
    if not has_display_sink:
        return

    has_display_check = (
        "$DISPLAY" in content or
        "${DISPLAY" in content or
        "DISPLAY" in content and ("fakesink" in content or "headless" in content.lower())
    )
    if not has_display_check:
        result.add(Severity.WARNING, "headless",
                   "Script uses video sink but does not check DISPLAY — "
                   "will fail on headless systems")


# ---------------------------------------------------------------------------
# Check 11: Smoke Test (optional, requires NPU)
# ---------------------------------------------------------------------------

def run_smoke_test(pipeline_str: str, result: ValidationResult,
                   timeout_sec: int = 30):
    """Run pipeline with videotestsrc for a brief smoke test."""
    # Replace source with videotestsrc
    smoke_pipeline = re.sub(
        r'(urisourcebin|filesrc|v4l2src|rtspsrc)\s+\S+',
        'videotestsrc num-buffers=5 ! video/x-raw,width=640,height=640,format=RGB',
        pipeline_str,
        count=1
    )
    # Replace display sink with fakesink
    smoke_pipeline = re.sub(
        r'(fpsdisplaysink|ximagesink|xvimagesink|autovideosink|glimagesink)\s*\S*',
        'fakesink sync=false',
        smoke_pipeline
    )

    cmd = f"gst-launch-1.0 {smoke_pipeline}"
    try:
        proc = subprocess.run(
            cmd, shell=True, capture_output=True, text=True,
            timeout=timeout_sec
        )
        if proc.returncode == 0:
            result.add(Severity.INFO, "smoke-test",
                       "Smoke test passed (videotestsrc → fakesink)")
        else:
            stderr_short = proc.stderr.strip()[:200]
            result.add(Severity.ERROR, "smoke-test",
                       f"Smoke test failed (exit {proc.returncode}): "
                       f"{stderr_short}")
    except subprocess.TimeoutExpired:
        result.add(Severity.ERROR, "smoke-test",
                   f"Smoke test timed out after {timeout_sec}s")
    except FileNotFoundError:
        result.add(Severity.WARNING, "smoke-test",
                   "gst-launch-1.0 not found — smoke test skipped")


# ---------------------------------------------------------------------------
# Main validation runner
# ---------------------------------------------------------------------------

def validate(script_path: str, smoke_test: bool = False,
             model_dir: Optional[str] = None) -> ValidationResult:
    """Run all validation checks on a pipeline script."""
    result = ValidationResult(script_path=script_path)

    if not os.path.isfile(script_path):
        result.add(Severity.ERROR, "file", f"Script not found: {script_path}")
        return result

    content = Path(script_path).read_text(encoding="utf-8", errors="replace")

    # Check 1: Syntax
    check_syntax(script_path, result)

    # Extract pipeline strings for element-level checks
    pipelines = extract_pipeline_strings(content)
    if not pipelines:
        result.add(Severity.WARNING, "pipeline-extract",
                   "Could not extract pipeline string from script — "
                   "skipping element-level checks")
        return result

    for idx, pipeline_str in enumerate(pipelines):
        if len(pipelines) > 1:
            result.add(Severity.INFO, "pipeline-extract",
                       f"Checking pipeline {idx + 1}/{len(pipelines)}")

        # Check 2: ID consistency
        check_id_matching(pipeline_str, result)

        # Check 3: Queue placement
        check_queue_placement(pipeline_str, result)

        # Check 4: Absolute paths
        check_absolute_paths(pipeline_str, result)

        # Check 5: Model path validation
        check_model_paths(pipeline_str, content, model_dir, result)

        # Check 7: RTSP patterns
        check_rtsp_patterns(pipeline_str, content, result)

        # Check 8: Broker patterns
        check_broker_patterns(pipeline_str, result)

        # Check 9: Element ordering
        check_element_ordering(pipeline_str, result)

        # Check 11: Smoke test (first pipeline only)
        if smoke_test and idx == 0:
            run_smoke_test(pipeline_str, result)

    # Check 6: Required files (operates on full content)
    check_required_files(script_path, content, result)

    # Check 10: Headless support
    check_headless_support(content, result)

    return result


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def parse_args():
    parser = argparse.ArgumentParser(
        description="Validate a dx_stream pipeline application"
    )
    parser.add_argument(
        "script", help="Path to the pipeline script (.sh or .py)"
    )
    parser.add_argument(
        "--smoke-test", action="store_true",
        help="Run a brief smoke test with videotestsrc (requires NPU)"
    )
    parser.add_argument(
        "--model-dir",
        help="Directory containing .dxnn model files for existence checks"
    )
    parser.add_argument(
        "--json", action="store_true",
        help="Output results as JSON"
    )
    return parser.parse_args()


def main():
    # Messages contain non-ASCII text; don't crash on a cp949 console.
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(errors="replace")
    args = parse_args()

    result = validate(
        script_path=args.script,
        smoke_test=args.smoke_test,
        model_dir=args.model_dir,
    )

    if args.json:
        output = {
            "script": result.script_path,
            "passed": result.passed,
            "errors": len(result.errors),
            "warnings": len(result.warnings),
            "findings": [
                {
                    "severity": f.severity.value,
                    "check": f.check,
                    "message": f.message,
                    "line": f.line,
                }
                for f in result.findings
            ],
        }
        print(json.dumps(output, indent=2))
    else:
        for finding in result.findings:
            print(finding)
        print(result.summary())

    sys.exit(0 if result.passed else 1)


if __name__ == "__main__":
    main()
