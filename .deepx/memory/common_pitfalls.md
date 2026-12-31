# Common Pitfalls — dx_stream

Domain-tagged known issues. Read at the start of every pipeline task.

---

## 1. [DX_STREAM] Generating 3.x Elements or Properties (removed in 4.0)

**Symptom:** `no element "dxpreprocess"`, `no property "preprocess-id"` or `no property "secondary-mode"` when the pipeline is parsed.
**Cause:** 3.x pipelines split inference into `dxpreprocess ! dxinfer ! dxpostprocess` linked by `preprocess-id`, with JSON `config-file-path` files. 4.0 merged them into `dxinfer`.
**Fix:** One `dxinfer` per model: `dxinfer model-path=... library-file-path=libdxpp_<form>.so postprocess-params=...`. Secondary: `mode=secondary target-inference-id=<primary inference-id>`. Check names with `gst-inspect-1.0 dxinfer`.

---

## 2. [DX_STREAM] Frame Rate Limiting Without `dxrate`

**Symptom:** `no element "dxrate"`, or frames are duplicated / PTS rewritten after `videorate`.
**Cause:** `dxrate` was removed in 4.0. Plain `videorate` duplicates frames to fill the rate.
**Fix:** Use `videorate max-rate=N drop-only=true` per input, before `dxinputselector`. Do not put `videorate` after a `compositor` fed by `dxoutputselector` (known stall).

---

## 3. [DX_STREAM] dxmsgbroker Must Follow dxmsgconv

**Symptom:** Caps negotiation fails or no messages are published.
**Cause:** `dxmsgbroker` consumes the messages produced by `dxmsgconv`, not video frames.
**Fix:** Always chain: `... ! dxinfer ... ! dxtracker ! dxmsgconv ! dxmsgbroker broker-name=mqtt conn-info=host:1883 topic=<t>`.

---

## 4. [DX_STREAM] Secondary Inference Runs on Every Object

**Symptom:** Secondary classifier is slow or runs on irrelevant objects.
**Cause:** A secondary `dxinfer` without filters runs on every object from every upstream `dxinfer`.
**Fix:** Set `inference-id` on the primary, then `mode=secondary target-inference-id=<id>` and, as needed, `target-class-id`, `min-object-width`, `min-object-height`, `interval` on the secondary. Cropping and resizing are automatic.

---

## 5. [DX_STREAM] dxinfer library-file-path Not Found

**Symptom:** ERROR at startup listing the `.so` files found in the dxpp directory.
**Cause:** A bare file name is looked up in `$DXPP_MODULE_PATH`, else `/opt/deepx/stream/lib/dxpp`; the name does not exist there (e.g. a 3.x `libpostprocess_yolov8n.so`).
**Fix:** Use a 4.0 library (`libdxpp_det_rows.so`, `libdxpp_pose_center.so`, `libdxpp_inst_proto.so`, `libdxpp_seg_map.so`, `libdxpp_depth_map.so`, `libdxpp_cls_topk.so`) or an absolute path to a user .so built against `dxpp/dxpp_postproc.h`. YOLO-family models have no built-in postprocess yet.

---

## 6. [DX_STREAM] Missing Queue After dxoutputselector or tee

**Symptom:** Pipeline hangs when one output branch blocks (e.g. a sink waiting for preroll).
**Cause:** Without a `queue`, one blocked branch of `dxoutputselector` or `tee` stalls all branches.
**Fix:** Put a `queue` after each `dxoutputselector` `src_%u` and at the start of each `tee` branch.

---

## 7. [UNIVERSAL] Headless Mode: Check DISPLAY Before Video Sink

**Symptom:** Pipeline crashes with "Could not open display" or "No display available" error.
**Cause:** Pipeline uses fpsdisplaysink or ximagesink on a headless server (SSH, Docker) without X11 forwarding.
**Fix:** Check `DISPLAY` environment variable. Use `fakesink sync=false` when no display is available.

```bash
if [ -z "$DISPLAY" ]; then
    SINK="fakesink sync=false"
else
    SINK="videoconvert ! fpsdisplaysink sync=false"
fi
```

---

## 8. [UNIVERSAL] DX-RT v2 Not Installed — dxinfer Cannot Open the NPU

**Symptom:** `dxinfer` posts `dxrt: DX-RT v2 is not installed; install ...`, or `gst-inspect-1.0 dxinfer` works but the pipeline fails at READY.
**Cause:** DX-Stream 4.0 does not bundle DX-RT. `dxinfer` loads the dxrt backend module at runtime and needs `dxrt-v2` (and `dxnio`).
**Fix:** Install `dxrt-v2` and `dxnio` per the DX-RT guide (see `docs/source/docs/02_DX-STREAM_Installation.md`, internal repository only). On DX-H1 hosts, `infer-backend=vnpu` needs `libdxvnpu` instead.

---

## 9. [DX_STREAM] dxtracker Before Any Box-Producing dxinfer

**Symptom:** No `track_id` values (all `TRACK_ID_NONE`).
**Cause:** `dxtracker` tracks the objects attached by an upstream `dxinfer`. Placed before it, or after a classification-only `dxinfer`, there are no boxes.
**Fix:** `... ! dxinfer ... library-file-path=libdxpp_det_rows.so ! dxtracker ! dxosd ! ...`. Objects appear only after `min-hits` (3) frames.

---

## 10. [DX_STREAM] dxgather Branch Without Matching Buffers

**Symptom:** `dxgather` output lacks the results of one branch.
**Cause:** `dxgather` merges Meta of buffers with the same PTS onto `sink_0`. A branch that changes timestamps (e.g. `videorate`) or drops frames has nothing to merge. `num-sources` no longer exists; pads are requested by linking `g.sink_N`.
**Fix:** Keep `tee` branches timestamp-preserving; only `dxinfer`/`queue` inside branches.

---

## 11. [UNIVERSAL] DX-Stream Plugin Not Found

**Symptom:** `gst-inspect-1.0 dxinfer` returns "No such element or plugin".
**Cause:** DX-Stream is not installed, a 3.x plugin or `GST_PLUGIN_PATH` from the 3.x `~/.bashrc` block hides it, or a source build is not on the plugin path.
**Fix:**
1. Install the deb (`sudo apt install ./dxstream_<ver>_<arch>.deb`) or build per `docs/source/docs/02_DX-STREAM_Installation.md` (`scripts/install_build_deps.sh`, `scripts/build.sh --install`; the doc is internal repository only).
2. Remove the 3.x `~/.bashrc` block (`# DeepX Stream GStreamer Plugin` … `- END`) and open a new shell.
3. `rm -f ~/.cache/gstreamer-1.0/registry.*.bin`, then `gst-inspect-1.0 dxinfer`.

---

## 12. [UNIVERSAL] Wrong Sample Video for Task Type

**Symptom:** Pipeline runs but produces zero detections or irrelevant
results during demo or validation — even though the model is correct.

**Cause:** Using a mismatched sample video for the model's vision task.
For example, running a face detection pipeline on `boat.mp4` (no faces),
or using a static landscape video for pose estimation (no people).

**Fix:** Select sample videos that match the model's task:

| Task | Recommended Video |
|---|---|
| Object Detection | `dogs.mp4`, `blackbox-city-road.mp4` |
| Face Detection | Video with people/faces |
| Pose Estimation | Video with people |
| General / Fallback | `boat.mp4` |

Update `run_*.sh` scripts to use task-appropriate default videos.

---

## 13. [DX_STREAM] dx-agent-dev Path Resolution Trap

**Symptom:** `run_<app>.sh` fails with "No such file or directory" for the model or sample video.
**Cause:** Paths are computed relative to the wrong directory. Example models and videos are downloaded by `examples/setup.sh` into `examples/assets/models` and `examples/assets/videos`.
**Fix:** In `dx-agent-dev/<session>/` scripts, resolve explicitly:

```bash
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DX_STREAM_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ASSETS="$DX_STREAM_ROOT/examples/assets"
[ -d "$ASSETS/models" ] || "$DX_STREAM_ROOT/examples/setup.sh"
MODEL_PATH="$ASSETS/models/$MODEL_NAME.dxnn"
```

---

## 14. [DX_STREAM] x264enc Without `tune=zerolatency` Causes Pipeline Deadlock

**Symptom:** Pipeline with `x264enc` (for file recording or tee-based dual
output) freezes immediately after entering PLAYING state. No frames are
processed, no output file is written. The pipeline appears to hang indefinitely.

**Cause:** By default, `x264enc` uses B-frames for better compression. B-frames
require buffering future frames before encoding the current frame. In a live
or real-time pipeline, this creates a deadlock: the encoder waits for frames
that haven't arrived yet, while upstream elements block waiting for the encoder
to consume buffers.

**Fix:** Always set `tune=zerolatency` on `x264enc`. This disables B-frames
and minimizes encoding latency, allowing the pipeline to process frames
without deadlock:

```bash
# Correct — pipeline flows smoothly
tee name=t \
  t. ! queue ! videoconvert ! fpsdisplaysink sync=false \
  t. ! queue ! videoconvert ! x264enc bitrate=4000 speed-preset=ultrafast tune=zerolatency ! h264parse ! mp4mux ! filesink location=output.mp4

# WRONG — pipeline deadlocks (no tune=zerolatency)
... ! x264enc bitrate=4000 speed-preset=ultrafast ! ...
```

**Note:** `tee` itself is safe for dual output (display + file). The deadlock
is caused by `x264enc` B-frame buffering, not by `tee` error propagation.
However, be aware that closing the display window will still send an error
to the shared bus — handle this with `bus.connect('message', ...)` if needed.

---

## 15. [DX_STREAM] pydxstream Import or Load Failure

**Symptom:** `ModuleNotFoundError: No module named 'pydxstream'`, or an `OSError` loading `libdxstream.so.4`. (The 3.x `pydxs` module no longer exists.)
**Cause:** The `pydxstream` wheel is not installed in the Python used, or `libdxstream.so.4` is not found (build tree without `LD_LIBRARY_PATH`).
**Fix:**
1. `pip install pydxstream-<version>-py3-none-any.whl` (release bundle), or `pip install ./python` from the source tree.
2. Build tree: `LD_LIBRARY_PATH=$PWD/build/src/meta`.
3. Guard generated code:
   ```python
   try:
       import pydxstream as dxs
   except ImportError:
       sys.exit("ERROR: pydxstream not installed (see python/README.md)")
   ```

---

## 16. [UNIVERSAL] setup.sh Missing Venv Detection / run.sh Using Placeholder Paths

**Symptom**: Running `./setup.sh` directly fails with import errors or package conflicts.
Running `./run.sh` shows `Model not found` or requires users to guess paths.

**Cause**: Agent generates setup.sh that assumes an activated venv, and run.sh
with `/path/to/<model>.dxnn` placeholders instead of real relative paths.

**Fix**:
1. **setup.sh** MUST run standalone: check PyGObject (`python3 -c "import gi"`), check
   `gst-inspect-1.0 dxinfer`, and run `examples/setup.sh` when the model is missing.
   4.0 needs no venv for pipelines; `pydxstream` is a plain pip wheel when probes are used.
2. **run.sh** and **README.md** MUST use real paths:
   - Model: `$(realpath ../../examples/assets/models/<model>.dxnn)` (GStreamer needs absolute)
   - Video: `../../examples/assets/videos/<video>`
   - Never use `/path/to/` placeholders

**Prevention**: Use the setup.sh/run.sh templates in `dx-agent-stream-build-pipeline.md`.

---

## 17. [UNIVERSAL] Overriding HARD GATE After User Says "Continue" — Unauthorized Bypass

- **Symptom**: Agent ran `sanity_check.sh --dx_rt` which failed (NPU device initialization failure).
  Agent ran `install.sh`, sanity check still failed. User said "use recommended defaults and work
  to completion". Agent reinterpreted this as permission to override the HARD GATE and continued
  building for 70+ minutes. Result: hybrid CPU/NPU workaround instead of proper NPU deployment.
- **Root Cause**: No explicit rule that user instructions cannot override the sanity check HARD GATE
  STOP. Agent rationalized "user wants me to continue" as overriding "STOP if still failing".
  Also marked the prerequisite check as "done" despite it never passing.
- **Fix**: The HARD GATE STOP is **unconditional**. Even explicit user instructions to continue
  do NOT override it. If NPU hardware initialization fails after install.sh:
  1. Inform user that a cold boot / system reboot is required
  2. STOP and wait for user to reboot and re-run `sanity_check.sh --dx_rt`
  3. NEVER proceed with code generation while sanity_check.sh is failing
  4. NEVER mark the prerequisite check as "done" when it actually failed
- **Prevention**: The HARD GATE rules now explicitly list "reinterpreting user's 'just continue' /
  'work to completion' / autopilot instructions as permission to override" as a PROHIBITED bypass.
