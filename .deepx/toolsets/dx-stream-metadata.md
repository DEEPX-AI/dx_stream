# dx_stream Metadata Reference (pydxstream, C API) — 4.0

> **Source of truth**: [`python/README.md`](../../python/README.md) (pydxstream),
> `docs/source/docs/04_Writing_Your_Own_Application.md` (C API `<dxstream/dxs_c_api.h>`, user .so interfaces; internal repository only),
> headers in `/opt/deepx/stream/include`. The 3.x `pydxs` package (`DXFrameMeta`,
> `DXObjectMeta`) no longer exists.

## Overview

`dxinfer` attaches one frame meta per buffer and adds objects to it. `dxtracker` fills
`track_id`; secondary `dxinfer` adds attributes/features to objects; primary classification
becomes frame attributes.

- **Python**: `pydxstream` — one pure-Python module (`ctypes` over `libdxstream.so.4`),
  installed from the wheel in the release bundle: `pip install pydxstream-<version>-py3-none-any.whl`.
  Python 3.8+, used with PyGObject (`gi`, `Gst`).
- **C/C++**: `#include <dxstream/dxs_c_api.h>`, link with `pkg-config --cflags --libs dxstream`
  (`PKG_CONFIG_PATH=/opt/deepx/stream/lib/pkgconfig`).

## Python API

| Function | |
|---|---|
| `dxs.get_frame(buffer)` | Read-only `Frame` or `None` |
| `dxs.writable(info)` | `with` block yielding a writable `Frame` (makes the probe buffer writable) |
| `dxs.writable_frame(buffer)` | For a buffer you own (appsrc, tests) |

| `Frame` | `Object` |
|---|---|
| `stream_id` `flags` `source_id` | `box` (`Rect`) `confidence` `label` `track_id` `label_name` `inference_id` |
| `objects` `add_object(box=, confidence=, label=, track_id=, label_name=)` `remove_object(o)` `merge_objects(src)` | `keypoints` `obb` `features`/`set_feature()` `mask`/`set_mask()` |
| `seg_map` `depth_map` | |
| `tensors(inference_id)` `add_tensor(...)` (needs `dxinfer attach-tensors=true`) | same |
| `attributes` `add_attribute(inference_id, label, score, name=)` | same |
| `add_user_bytes(type, bytes)` `get_user_bytes(type)` | same |

Constants: `LABEL_NONE` (-1), `TRACK_ID_NONE` (0), `FRAME_FLAG_NOT_INFERRED` (1), `DType`.

## Probe example

```python
import gi
gi.require_version('Gst', '1.0')
from gi.repository import Gst, GLib
import pydxstream as dxs

Gst.init(None)
pipeline = Gst.parse_launch(
    'filesrc location=/abs/video.mp4 ! decodebin ! '
    'dxinfer name=det model-path=/abs/ssd-mobilenetv2-lite_300x300.dxnn keep-ratio=false '
    'library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! '
    'dxtracker name=trk ! dxosd ! videoconvert ! fakesink sync=false'
)

def on_buffer(pad, info):
    frame = dxs.get_frame(info.get_buffer())
    if frame:
        for obj in frame.objects:
            print(obj.label_name, obj.confidence, obj.box, obj.track_id)
    return Gst.PadProbeReturn.OK

pipeline.get_by_name('trk').get_static_pad('src').add_probe(Gst.PadProbeType.BUFFER, on_buffer)
pipeline.set_state(Gst.State.PLAYING)
bus = pipeline.get_bus()
bus.timed_pop_filtered(Gst.CLOCK_TIME_NONE, Gst.MessageType.EOS | Gst.MessageType.ERROR)
pipeline.set_state(Gst.State.NULL)
```

Editing results:

```python
def probe(pad, info):
    with dxs.writable(info) as frame:
        for obj in frame.objects:          # snapshot list: removing while looping is safe
            if obj.confidence < 0.5:
                frame.remove_object(obj)
    return Gst.PadProbeReturn.OK
```

## Rules

- Writing a read-only `Frame` raises `PermissionError`; wrappers from `writable(info)` raise
  `ReferenceError` outside the `with` block.
- Take `info.get_buffer()` **after** `writable(info)`; an earlier reference forces a copy.
- Coordinates are frame pixels (roi and letterbox already applied).
- `FRAME_FLAG_NOT_INFERRED` marks frames skipped by `interval` or a failed inference.
- User meta from Python is bytes only (use `pickle.dumps` for objects).

## User .so interfaces (C)

| Purpose | Header | Element property |
|---|---|---|
| Postprocess | `dxpp/dxpp_postproc.h` (entry `dxpp_postproc_entry`) | `dxinfer library-file-path` |
| Preprocess | `dxstream/dxs_preproc.h` | `dxinfer preprocess-library-file-path` |
| Message conversion | `dxstream/dxs_msgconv.h` | `dxmsgconv library-file-path` |

3.x user libraries (`function-name`, JSON configs) must be ported to these 4.0 headers and rebuilt.
See `docs/source/docs/04_Writing_Your_Own_Application.md` (internal repository only) for examples.
