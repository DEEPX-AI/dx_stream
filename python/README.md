# pydxstream

Read and edit DX-Stream metadata from Python pad probes. `pydxstream` is one pure-Python module
that wraps the C API of `libdxstream.so.4` with `ctypes`: no build step, one wheel
(`py3-none-any`) for Linux (x86_64, aarch64) and Windows (x64). Use it with PyGObject (`gi`, `Gst`).

## Install

```sh
pip install pydxstream-<version>-py3-none-any.whl   # Python 3.8 or later
```

Building the wheel from this directory: `pip wheel --no-deps -w dist python/` (setuptools 61 or
later).

The wheel is shipped in the release bundle, not in the deb or MSI.

Linux: the module loads `libdxstream.so.4` by soname first, so it shares the copy the DX-Stream
plugin already loaded, then `/opt/deepx/stream/lib/libdxstream.so.4`. In a build tree, put the
library directory on `LD_LIBRARY_PATH`.

Windows: the module loads `dxstream-4.dll`, `gstreamer-1.0-0.dll` and `glib-2.0-0.dll`, each from
the first of: the copy already loaded in the process (so it shares the plugin's), `PATH`,
`%DXSTREAM_ROOT%\bin`, the MSI install dir `%ProgramFiles%\DEEPX\DX-Stream\bin`,
`%GSTREAMER_1_0_ROOT_MSVC_X86_64%\bin`. It adds each found directory with `os.add_dll_directory`.
PyGObject has no Windows wheel on PyPI: use the one in the GStreamer MSVC runtime
(`<GStreamer>\lib\site-packages`, built for one Python version, for example cp39 in 1.28) with
that Python version, with `PYGI_DLL_DIRS=<GStreamer>\bin`.

## Use

```python
import pydxstream as dxs

def probe(pad, info):
    # write: makes the buffer writable and gives its frame meta (added when missing)
    with dxs.writable(info) as frame:
        for obj in frame.objects:            # a snapshot list: removing while looping is safe
            if obj.confidence < 0.5:
                frame.remove_object(obj)
        frame.add_object(box=(10, 20, 30, 40), confidence=0.9, label=0, label_name="person")

    # read: take the buffer after writable(), which may replace it
    frame = dxs.get_frame(info.get_buffer())  # None when the buffer has no frame meta
    return Gst.PadProbeReturn.OK

pad.add_probe(Gst.PadProbeType.BUFFER, probe)
```

`examples/probe_example.py` runs without an NPU, or takes a pipeline with an element named `probe`.

## API

| Function | |
|---|---|
| `get_frame(buffer)` | read-only `Frame` or `None`. The `Frame` keeps the buffer alive |
| `writable(info)` | `with` block: makes the probe's buffer writable (copies it into `info` when shared) and yields a writable `Frame` |
| `writable_frame(buffer)` | for a buffer you own (appsrc, tests). `ValueError` when the buffer is shared |

| `Frame` | `Object` |
|---|---|
| `stream_id` `flags` `source_id` (str or `None`; `None`/`''` clears) | `box` (`Rect`) `confidence` `label` `track_id` `label_name` `inference_id` `flags` |
| `objects` `add_object(box=, confidence=, label=, track_id=, label_name=)` `remove_object(o)` `merge_objects(src)` | `keypoints` (`[Point]`) `obb` (`Obb`) `features`/`set_feature()` `mask`/`set_mask()` |
| `seg_map`/`set_seg_map(data, w, h, area)` `depth_map`/`set_depth_map(...)` | |
| `tensors(inference_id)` `add_tensor(inference_id, data, dtype=, dims=, name=)` | same |
| `attributes` (`[Attribute]`) `add_attribute(inference_id, label, score, name=)` | same |
| `add_user_bytes(type, bytes)` `get_user_bytes(type)` `user_meta` | same |

- `Tensor`: `name` `dtype` (`DType`) `dims` `data` (bytes) `to_numpy()`. `add_tensor` takes dtype
  and dims from a numpy array.
- Constants: `LABEL_NONE` (-1), `TRACK_ID_NONE` (0), `FRAME_FLAG_NOT_INFERRED` (1), `OBJECT_FLAG_PREDICTED` (1), `DType`.

## Rules

- Writing to a read-only `Frame` raises `PermissionError`.
- The `Frame` of `writable(info)` and the `Object`s and `Tensor`s taken from it raise
  `ReferenceError` outside the `with` block: they hold C pointers, so misuse raises instead of
  crashing.
- A removed `Object` raises `ReferenceError` in every wrapper taken from the same `Frame`
  (including an `objects` list taken before the removal). Wrappers from another `Frame` of the
  same buffer (another `get_frame()`) are not tracked: take them again after removing.
- Getters return copies (bytes, `array('f')`, namedtuples) that stay valid after the buffer is
  gone. Reading a large tensor every frame costs a copy.
- A `Gst.Buffer` taken with `info.get_buffer()` before `writable(info)` holds one more reference,
  so `writable()` copies the buffer and the earlier object still refers to the old one. Take it
  after writing.
- To copy a buffer with its meta, use `buffer.copy_deep()`. `Gst.Buffer.copy()` may only add a
  reference (it does with GStreamer 1.16 and PyGObject 3.36), so both objects are the same buffer.
- User meta from Python is bytes only (a GBytes, carried into buffer copies). Attach Python
  objects as `pickle.dumps(...)`: the meta is freed on a streaming thread without the GIL.
- Use `get_user_bytes(type)` only for types attached with `add_user_bytes`. C code that attaches
  another structure with the same type number would be misread; agree on type ranges with the C
  side. For other types, `user_meta` gives the address only.
- Do not write one buffer from several threads at once (same as the C API).
