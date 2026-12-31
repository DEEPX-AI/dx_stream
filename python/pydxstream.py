"""DX-Stream metadata access from Python pad probes (ctypes over libdxstream.so.4 / dxstream-4.dll).

Read:   frame = pydxstream.get_frame(buffer)          # None when the buffer has no meta
Write:  with pydxstream.writable(info) as frame: ...  # inside a BUFFER pad probe

Handles (Frame, Object, Tensor) point into C memory. They raise ReferenceError
once the frame leaves its `with` block or the object is removed (tracked per Frame
wrapper), instead of crashing.
Getters return copies, so returned bytes/arrays stay valid after the buffer is gone.
"""
import ctypes as C
import os
import sys
from array import array
from collections import namedtuple
from contextlib import contextmanager
from enum import IntEnum

# PEP 440 form of release.ver; tests/public/python checks it against the dxstream package
__version__ = "4.0.0"

__all__ = [
    "LABEL_NONE", "TRACK_ID_NONE", "FRAME_FLAG_NOT_INFERRED", "OBJECT_FLAG_PREDICTED", "DType",
    "Rect", "Point", "Obb", "Attribute", "Mask", "Map",
    "Frame", "Object", "Tensor", "get_frame", "writable", "writable_frame",
]

LABEL_NONE = -1
TRACK_ID_NONE = 0
FRAME_FLAG_NOT_INFERRED = 1 << 0  # a primary dxinfer passed the frame without detection results
OBJECT_FLAG_PREDICTED = 1 << 0  # dxtracker appended the object from track prediction only


class DType(IntEnum):
    NONE = 0
    F32 = 1
    U8 = 2
    I8 = 3
    U16 = 4
    I16 = 5
    I32 = 6
    I64 = 7
    U32 = 8
    U64 = 9
    BBOX = 10
    FACE = 11
    POSE = 12
    F16 = 13


_NUMPY_DTYPE = {DType.F32: "<f4", DType.U8: "u1", DType.I8: "i1", DType.U16: "<u2",
                DType.I16: "<i2", DType.I32: "<i4", DType.I64: "<i8", DType.U32: "<u4",
                DType.U64: "<u8", DType.F16: "<f2"}
_FORMAT_DTYPE = {"f": DType.F32, "B": DType.U8, "b": DType.I8, "H": DType.U16, "h": DType.I16,
                 "i": DType.I32, "q": DType.I64, "I": DType.U32, "Q": DType.U64, "e": DType.F16}
# C long is 32-bit on Windows
_FORMAT_DTYPE.update({"l": DType.I64, "L": DType.U64} if C.sizeof(C.c_long) == 8 else
                     {"l": DType.I32, "L": DType.U32})

Rect = namedtuple("Rect", "x1 y1 x2 y2")
Point = namedtuple("Point", "x y z score")
Obb = namedtuple("Obb", "cx cy w h angle")
Attribute = namedtuple("Attribute", "inference_id label score name")
Mask = namedtuple("Mask", "data width height")
Map = namedtuple("Map", "data width height area")


def _load(*names):
    err = None
    for name in names:
        try:
            return C.CDLL(name)
        except OSError as e:
            err = e
    raise OSError("cannot load %s: %s" % (names[0], err))


def _win_dirs():
    root = os.environ.get("DXSTREAM_ROOT")
    gst = os.environ.get("GSTREAMER_1_0_ROOT_MSVC_X86_64")
    dirs = os.environ.get("PATH", "").split(os.pathsep) + [
        root and os.path.join(root, "bin"),
        os.path.join(os.environ.get("ProgramFiles", r"C:\Program Files"), "DEEPX", "DX-Stream", "bin"),
        gst and os.path.join(gst, "bin")]
    return [d for d in dirs if d and os.path.isdir(d)]


def _load_win(name):
    """Already loaded module first (shares the plugin's meta GType), then PATH, DXSTREAM_ROOT\\bin,
    the MSI install dir and GStreamer's bin. Each found dir is added for the next DLL's dependencies."""
    k32 = C.WinDLL("kernel32")
    k32.GetModuleHandleW.restype = C.c_void_p
    k32.GetModuleHandleW.argtypes = [C.c_wchar_p]
    k32.GetModuleFileNameW.argtypes = [C.c_void_p, C.c_wchar_p, C.c_uint32]
    h = k32.GetModuleHandleW(name)
    if h:
        buf = C.create_unicode_buffer(32768)
        k32.GetModuleFileNameW(h, buf, len(buf))
        _dll_dirs.append(os.add_dll_directory(os.path.dirname(buf.value)))
        return C.CDLL(name, handle=h)
    for d in _win_dirs():
        path = os.path.join(d, name)
        if os.path.isfile(path):
            _dll_dirs.append(os.add_dll_directory(d))
            return C.CDLL(path)
    raise OSError("cannot find %s in PATH, DXSTREAM_ROOT\\bin, the DX-Stream install dir "
                  "or GSTREAMER_1_0_ROOT_MSVC_X86_64\\bin" % name)


if sys.platform == "win32":
    _dll_dirs = []  # keeps os.add_dll_directory alive
    _glib = _load_win("glib-2.0-0.dll")
    _gst = _load_win("gstreamer-1.0-0.dll")
    _lib = _load_win("dxstream-4.dll")
elif sys.platform.startswith("linux"):
    # soname first: reuses the copy the plugin already loaded, so both share one meta GType
    _lib = _load("libdxstream.so.4", "/opt/deepx/stream/lib/libdxstream.so.4")
    _gst = _load("libgstreamer-1.0.so.0")
    _glib = _load("libglib-2.0.so.0")
else:
    raise ImportError("pydxstream supports Linux and Windows, not %s" % sys.platform)


class _Rect(C.Structure):
    _fields_ = [(n, C.c_float) for n in Rect._fields]


class _Point(C.Structure):
    _fields_ = [(n, C.c_float) for n in Point._fields]


class _Frame(C.Structure):
    # GstMeta {flags, info} then the public dxs_frame_t fields
    _fields_ = [("_flags", C.c_int), ("_info", C.c_void_p), ("stream_id", C.c_uint32),
                ("flags", C.c_uint32)]


class _Object(C.Structure):
    _fields_ = [("box", _Rect), ("confidence", C.c_float), ("label", C.c_int32),
                ("track_id", C.c_uint64), ("inference_id", C.c_uint32), ("flags", C.c_uint32)]


class _ProbeInfo(C.Structure):
    _fields_ = [("type", C.c_int), ("id", C.c_ulong), ("data", C.c_void_p)]


_PROBE_TYPE_BUFFER = 1 << 4

_P, _U32, _F, _B, _S = C.c_void_p, C.c_uint32, C.c_float, C.c_bool, C.c_char_p
_PU32, _PF, _PR = C.POINTER(C.c_uint32), C.POINTER(C.c_float), C.POINTER(_Rect)


def _proto(lib, name, res, *args):
    f = getattr(lib, name)
    f.restype = res
    f.argtypes = args


for _sig in [
    ("dxs_buffer_get_frame_meta", _P, _P),
    ("dxs_buffer_get_or_add_frame_meta", _P, _P),
    ("dxs_frame_set_source_id", _B, _P, _S),
    ("dxs_frame_get_source_id", _S, _P),
    ("dxs_frame_get_num_objects", _U32, _P),
    ("dxs_frame_get_object", _P, _P, _U32),
    ("dxs_frame_add_object", _P, _P),
    ("dxs_frame_remove_object", _B, _P, _P),
    ("dxs_frame_add_attribute", _B, _P, _U32, C.c_int32, _F, _S),
    ("dxs_frame_get_num_attributes", _U32, _P),
    ("dxs_frame_get_attribute", _B, _P, _U32, _PU32, C.POINTER(C.c_int32), _PF, C.POINTER(_S)),
    ("dxs_frame_merge_objects", _B, _P, _P),
    ("dxs_frame_set_seg_map", _B, _P, _P, _U32, _U32, _Rect),
    ("dxs_frame_get_seg_map", _P, _P, _PU32, _PU32, _PR),
    ("dxs_frame_set_depth_map", _B, _P, _P, _U32, _U32, _Rect),
    ("dxs_frame_get_depth_map", _P, _P, _PU32, _PU32, _PR),
    ("dxs_frame_add_user_meta", _B, _P, _U32, _P, _P, _P),
    ("dxs_frame_get_num_user_meta", _U32, _P),
    ("dxs_frame_get_user_meta", _P, _P, _U32, _PU32),
    ("dxs_frame_add_tensor", _B, _P, _U32, _S, _U32, _PU32, _U32, _P, C.c_size_t),
    ("dxs_frame_get_num_tensors", _U32, _P, _U32),
    ("dxs_frame_get_tensor", _P, _P, _U32, _U32),
    ("dxs_object_set_label_name", _B, _P, _S),
    ("dxs_object_get_label_name", _S, _P),
    ("dxs_object_set_keypoints", _B, _P, _P, _U32),
    ("dxs_object_get_keypoints", _P, _P, _PU32),
    ("dxs_object_set_obb", _B, _P, _F, _F, _F, _F, _F),
    ("dxs_object_get_obb", _B, _P, _PF, _PF, _PF, _PF, _PF),
    ("dxs_object_add_attribute", _B, _P, _U32, C.c_int32, _F, _S),
    ("dxs_object_get_num_attributes", _U32, _P),
    ("dxs_object_get_attribute", _B, _P, _U32, _PU32, C.POINTER(C.c_int32), _PF, C.POINTER(_S)),
    ("dxs_object_set_feature", _B, _P, _U32, _P, _U32),
    ("dxs_object_get_num_features", _U32, _P),
    ("dxs_object_get_feature_at", _P, _P, _U32, _PU32, _PU32),
    ("dxs_object_set_mask", _B, _P, _P, _U32, _U32),
    ("dxs_object_get_mask", _P, _P, _PU32, _PU32),
    ("dxs_object_add_user_meta", _B, _P, _U32, _P, _P, _P),
    ("dxs_object_get_num_user_meta", _U32, _P),
    ("dxs_object_get_user_meta", _P, _P, _U32, _PU32),
    ("dxs_object_add_tensor", _B, _P, _U32, _S, _U32, _PU32, _U32, _P, C.c_size_t),
    ("dxs_object_get_num_tensors", _U32, _P, _U32),
    ("dxs_object_get_tensor", _P, _P, _U32, _U32),
    ("dxs_tensor_get_name", _S, _P),
    ("dxs_tensor_get_dtype", _U32, _P),
    ("dxs_tensor_get_dims", _P, _P, _PU32),
    ("dxs_tensor_get_data", _P, _P, C.POINTER(C.c_size_t)),
]:
    _proto(_lib, *_sig)
del _sig

_proto(_gst, "gst_mini_object_make_writable", _P, _P)
_proto(_gst, "gst_mini_object_is_writable", C.c_int, _P)
_proto(_glib, "g_bytes_new", _P, _P, C.c_size_t)
_proto(_glib, "g_bytes_get_data", _P, _P, C.POINTER(C.c_size_t))
_proto(_glib, "g_bytes_unref", None, _P)
# C function pointers, so copy/free run on any streaming thread without the GIL
_BYTES_COPY = C.cast(_glib.g_bytes_ref, C.c_void_p).value
_BYTES_FREE = C.cast(_glib.g_bytes_unref, C.c_void_p).value


def _check(ok, what):
    if not ok:
        raise RuntimeError("%s failed" % what)


def _str_in(s):
    return None if s is None else s.encode()


def _str_out(b):
    return None if b is None else b.decode(errors="replace")


def _rect(r):
    return _Rect(*(float(v) for v in r))


def _u8(data):
    if not isinstance(data, (list, tuple)) and memoryview(data).itemsize != 1:
        raise TypeError("uint8 data required")
    return bytes(data)


def _f32(data):
    if isinstance(data, (list, tuple)):
        return array("f", data).tobytes()
    mv = memoryview(data)
    if mv.format.lstrip("<=@") != "f":
        raise TypeError("float32 data required, got format %r" % mv.format)
    return mv.tobytes()


def _copy(ptr, size):
    return C.string_at(ptr, size) if ptr and size else b""


def _floats(ptr, n):
    out = array("f")
    out.frombytes(_copy(ptr, n * 4))
    return out


def _points(ptr, n):
    if not ptr:
        return []
    return [Point(p.x, p.y, p.z, p.score) for p in (_Point * n).from_address(ptr)]


def _points_in(pts):
    pts = list(pts)
    return (_Point * len(pts))(*(_Point(*map(float, p)) for p in pts)), len(pts)


def _buffer_addr(buffer):
    if isinstance(buffer, int):
        return buffer
    if getattr(getattr(buffer, "__gtype__", None), "name", None) != "GstBuffer":
        raise TypeError("Gst.Buffer expected, got %s" % type(buffer).__name__)
    return hash(buffer)  # PyGObject hashes boxed wrappers by their C pointer


def _info_addr(info):
    if isinstance(info, int):
        return info
    if type(info).__name__ != "PadProbeInfo":
        raise TypeError("Gst.PadProbeInfo expected, got %s" % type(info).__name__)
    return hash(info)


class _Field:
    def __init__(self, struct, name):
        self.struct, self.name = struct, name

    def __get__(self, obj, cls):
        if obj is None:
            return self
        return getattr(self.struct.from_address(obj._ptr()), self.name)

    def __set__(self, obj, value):
        setattr(self.struct.from_address(obj._wptr()), self.name, value)


class _UserMeta:
    """User meta shared by Frame and Object. Python attaches bytes as GBytes."""
    __slots__ = ()

    def add_user_bytes(self, type_id, data):
        """Attach immutable bytes; carried into buffer copies."""
        data = bytes(data)
        p = self._wptr()
        gb = _glib.g_bytes_new(data, len(data))
        try:
            ok = self._add_user(p, type_id, gb, _BYTES_COPY, _BYTES_FREE)
        except BaseException:
            _glib.g_bytes_unref(gb)
            raise
        if not ok:
            _glib.g_bytes_unref(gb)
            raise RuntimeError("add_user_meta failed")

    @property
    def user_meta(self):
        """[(type_id, address)] of every item. Interpret an address only if you know its type."""
        p, out, t = self._ptr(), [], C.c_uint32()
        for i in range(self._num_user(p)):
            addr = self._get_user(p, i, C.byref(t))
            out.append((t.value, addr))
        return out

    def get_user_bytes(self, type_id):
        """Payloads of items with type_id. Only valid for types attached with add_user_bytes."""
        out, size = [], C.c_size_t()
        for t, addr in self.user_meta:
            if t == type_id:
                out.append(_copy(_glib.g_bytes_get_data(addr, C.byref(size)), size.value))
        return out


class _Attributes:
    """Classification results (secondary dxinfer or app), in insertion order."""
    __slots__ = ()

    @property
    def attributes(self):
        """[Attribute(inference_id, label, score, name)]."""
        p, out = self._ptr(), []
        iid, lab, sc, nm = C.c_uint32(), C.c_int32(), C.c_float(), C.c_char_p()
        for i in range(self._num_attr(p)):
            if self._get_attr(p, i, C.byref(iid), C.byref(lab), C.byref(sc), C.byref(nm)):
                out.append(Attribute(iid.value, lab.value, sc.value, _str_out(nm.value)))
        return out

    def add_attribute(self, inference_id, label, score, name=None):
        _check(self._add_attr(self._wptr(), inference_id, label, score, _str_in(name)),
               "add_attribute")


class _Tensors:
    __slots__ = ()

    def tensors(self, inference_id):
        p = self._ptr()
        return [Tensor(self._get_tensor(p, inference_id, i), self)
                for i in range(self._num_tensors(p, inference_id))]

    def add_tensor(self, inference_id, data, dtype=None, dims=None, name=None):
        """Copy data (bytes or any buffer, e.g. numpy). dtype/dims default to the buffer's."""
        mv = memoryview(data)
        if dtype is None:
            dtype = _FORMAT_DTYPE.get(mv.format.lstrip("<=@"))
            if dtype is None:
                raise TypeError("cannot infer dtype from format %r" % mv.format)
        dims = list(mv.shape if dims is None else dims)
        raw = mv.tobytes()
        _check(self._add_tensor(self._wptr(), inference_id, _str_in(name), int(dtype),
                                (C.c_uint32 * len(dims))(*dims), len(dims), raw, len(raw)),
               "add_tensor")


class Frame(_UserMeta, _Attributes, _Tensors):
    """Frame meta of one buffer. Writes raise PermissionError unless writable."""
    __slots__ = ("_p", "_owner", "_writable", "_removed")

    _add_user = staticmethod(_lib.dxs_frame_add_user_meta)
    _num_user = staticmethod(_lib.dxs_frame_get_num_user_meta)
    _get_user = staticmethod(_lib.dxs_frame_get_user_meta)
    _add_tensor = staticmethod(_lib.dxs_frame_add_tensor)
    _num_tensors = staticmethod(_lib.dxs_frame_get_num_tensors)
    _get_tensor = staticmethod(_lib.dxs_frame_get_tensor)
    _add_attr = staticmethod(_lib.dxs_frame_add_attribute)
    _num_attr = staticmethod(_lib.dxs_frame_get_num_attributes)
    _get_attr = staticmethod(_lib.dxs_frame_get_attribute)

    stream_id = _Field(_Frame, "stream_id")
    flags = _Field(_Frame, "flags")

    def __init__(self, ptr, owner, writable):
        self._p, self._owner, self._writable = ptr, owner, writable
        self._removed = {}  # object address -> removal count; detects stale wrappers on reuse

    def _ptr(self):
        if self._p is None:
            raise ReferenceError("frame used outside its probe / with block")
        return self._p

    def _wptr(self):
        p = self._ptr()
        if not self._writable:
            raise PermissionError("read-only frame; use pydxstream.writable(info)")
        return p

    @property
    def writable(self):
        return self._writable

    @property
    def source_id(self):
        """dxinputselector sink pad source-id, or None. Setting None or '' clears it."""
        return _str_out(_lib.dxs_frame_get_source_id(self._ptr()))

    @source_id.setter
    def source_id(self, sid):
        _check(_lib.dxs_frame_set_source_id(self._wptr(), _str_in(sid)), "set_source_id")

    @property
    def objects(self):
        """Snapshot list. Removing objects while looping over it is safe."""
        p = self._ptr()
        return [Object(_lib.dxs_frame_get_object(p, i), self)
                for i in range(_lib.dxs_frame_get_num_objects(p))]

    def add_object(self, box=None, confidence=None, label=None, track_id=None, label_name=None):
        o = _lib.dxs_frame_add_object(self._wptr())
        _check(o, "add_object")
        obj = Object(o, self)
        for k, v in (("box", box), ("confidence", confidence), ("label", label),
                     ("track_id", track_id), ("label_name", label_name)):
            if v is not None:
                setattr(obj, k, v)
        return obj

    def remove_object(self, obj):
        """Remove obj. Every wrapper of it taken from this Frame raises ReferenceError afterwards."""
        if obj._frame is not self:
            raise ValueError("object belongs to another frame")
        p = obj._ptr()
        if not _lib.dxs_frame_remove_object(self._wptr(), p):
            raise ValueError("object not in frame")
        self._removed[p] = self._removed.get(p, 0) + 1
        obj._p = None

    def merge_objects(self, src):
        """Merge objects of src into this frame by object id (as dxgather does)."""
        _check(_lib.dxs_frame_merge_objects(self._wptr(), src._ptr()), "merge_objects")

    def _map(self, getter, conv):
        w, h, area = C.c_uint32(), C.c_uint32(), _Rect()
        ptr = getter(self._ptr(), C.byref(w), C.byref(h), C.byref(area))
        if not ptr:
            return None
        return Map(conv(ptr, w.value * h.value), w.value, h.value,
                   Rect(area.x1, area.y1, area.x2, area.y2))

    @property
    def seg_map(self):
        """Map(bytes, w, h, area) or None."""
        return self._map(_lib.dxs_frame_get_seg_map, _copy)

    def set_seg_map(self, data, width, height, area):
        data = _u8(data)
        if len(data) != width * height:
            raise ValueError("seg map needs width*height bytes")
        _check(_lib.dxs_frame_set_seg_map(self._wptr(), data, width, height, _rect(area)),
               "set_seg_map")

    @property
    def depth_map(self):
        """Map(array('f'), w, h, area) or None."""
        return self._map(_lib.dxs_frame_get_depth_map, _floats)

    def set_depth_map(self, data, width, height, area):
        data = _f32(data)
        if len(data) != width * height * 4:
            raise ValueError("depth map needs width*height floats")
        _check(_lib.dxs_frame_set_depth_map(self._wptr(), data, width, height, _rect(area)),
               "set_depth_map")

    def __repr__(self):
        if self._p is None:
            return "<pydxstream.Frame invalid>"
        return "<pydxstream.Frame stream_id=%d objects=%d%s>" % (
            self.stream_id, _lib.dxs_frame_get_num_objects(self._p),
            "" if self._writable else " read-only")


class Object(_UserMeta, _Attributes, _Tensors):
    __slots__ = ("_p", "_frame", "_epoch")

    _add_user = staticmethod(_lib.dxs_object_add_user_meta)
    _num_user = staticmethod(_lib.dxs_object_get_num_user_meta)
    _get_user = staticmethod(_lib.dxs_object_get_user_meta)
    _add_tensor = staticmethod(_lib.dxs_object_add_tensor)
    _num_tensors = staticmethod(_lib.dxs_object_get_num_tensors)
    _get_tensor = staticmethod(_lib.dxs_object_get_tensor)
    _add_attr = staticmethod(_lib.dxs_object_add_attribute)
    _num_attr = staticmethod(_lib.dxs_object_get_num_attributes)
    _get_attr = staticmethod(_lib.dxs_object_get_attribute)

    confidence = _Field(_Object, "confidence")
    label = _Field(_Object, "label")
    track_id = _Field(_Object, "track_id")
    inference_id = _Field(_Object, "inference_id")
    flags = _Field(_Object, "flags")

    def __init__(self, ptr, frame):
        self._p, self._frame = ptr, frame
        self._epoch = frame._removed.get(ptr, 0)

    def _ptr(self):
        self._frame._ptr()
        if self._p is None or self._frame._removed.get(self._p, 0) != self._epoch:
            raise ReferenceError("object was removed")
        return self._p

    def _wptr(self):
        self._frame._wptr()
        return self._ptr()

    @property
    def box(self):
        b = _Object.from_address(self._ptr()).box
        return Rect(b.x1, b.y1, b.x2, b.y2)

    @box.setter
    def box(self, r):
        _Object.from_address(self._wptr()).box = _rect(r)

    @property
    def label_name(self):
        return _str_out(_lib.dxs_object_get_label_name(self._ptr()))

    @label_name.setter
    def label_name(self, name):
        _check(_lib.dxs_object_set_label_name(self._wptr(), _str_in(name)), "set_label_name")

    @property
    def keypoints(self):
        n = C.c_uint32()
        return _points(_lib.dxs_object_get_keypoints(self._ptr(), C.byref(n)), n.value)

    @keypoints.setter
    def keypoints(self, pts):
        """Sequence of (x, y, z, score)."""
        arr, n = _points_in(pts)
        _check(_lib.dxs_object_set_keypoints(self._wptr(), arr, n), "set_keypoints")

    @property
    def obb(self):
        v = [C.c_float() for _ in range(5)]
        if not _lib.dxs_object_get_obb(self._ptr(), *map(C.byref, v)):
            return None
        return Obb(*(x.value for x in v))

    @obb.setter
    def obb(self, v):
        """(cx, cy, w, h, angle)."""
        _check(_lib.dxs_object_set_obb(self._wptr(), *map(float, v)), "set_obb")

    @property
    def features(self):
        """{inference_id: array('f')}."""
        p, out, fid, n = self._ptr(), {}, C.c_uint32(), C.c_uint32()
        for i in range(_lib.dxs_object_get_num_features(p)):
            v = _lib.dxs_object_get_feature_at(p, i, C.byref(fid), C.byref(n))
            out[fid.value] = _floats(v, n.value)
        return out

    def set_feature(self, inference_id, values):
        data = _f32(values)
        if not data:
            raise ValueError("feature must not be empty")
        _check(_lib.dxs_object_set_feature(self._wptr(), inference_id, data, len(data) // 4),
               "set_feature")

    @property
    def mask(self):
        """Mask(bytes, w, h) or None."""
        w, h = C.c_uint32(), C.c_uint32()
        ptr = _lib.dxs_object_get_mask(self._ptr(), C.byref(w), C.byref(h))
        return Mask(_copy(ptr, w.value * h.value), w.value, h.value) if ptr else None

    def set_mask(self, data, width, height):
        data = _u8(data)
        if len(data) != width * height:
            raise ValueError("mask needs width*height bytes")
        _check(_lib.dxs_object_set_mask(self._wptr(), data, width, height), "set_mask")

    def __repr__(self):
        try:
            self._ptr()
        except ReferenceError:
            return "<pydxstream.Object invalid>"
        return "<pydxstream.Object label=%d conf=%.3f box=(%.1f, %.1f, %.1f, %.1f) track_id=%d>" % (
            (self.label, self.confidence) + tuple(self.box) + (self.track_id,))


class Tensor:
    __slots__ = ("_p", "_owner")

    def __init__(self, ptr, owner):
        self._p, self._owner = ptr, owner

    def _ptr(self):
        self._owner._ptr()
        return self._p

    @property
    def name(self):
        return _str_out(_lib.dxs_tensor_get_name(self._ptr()))

    @property
    def dtype(self):
        v = _lib.dxs_tensor_get_dtype(self._ptr())
        try:
            return DType(v)
        except ValueError:
            return v

    @property
    def dims(self):
        rank = C.c_uint32()
        ptr = _lib.dxs_tensor_get_dims(self._ptr(), C.byref(rank))
        return tuple((C.c_uint32 * rank.value).from_address(ptr)) if ptr else ()

    @property
    def data(self):
        size = C.c_size_t()
        return _copy(_lib.dxs_tensor_get_data(self._ptr(), C.byref(size)), size.value)

    def to_numpy(self):
        """Copy as a numpy array shaped by dims (flat uint8 for BBOX/FACE/POSE)."""
        import numpy as np
        dt = _NUMPY_DTYPE.get(self.dtype)
        if dt is None:
            return np.frombuffer(self.data, np.uint8)
        return np.frombuffer(self.data, dt).reshape(self.dims or -1)

    def __repr__(self):
        try:
            self._ptr()
        except ReferenceError:
            return "<pydxstream.Tensor invalid>"
        return "<pydxstream.Tensor %s %s %s>" % (self.name, getattr(self.dtype, "name", self.dtype),
                                         self.dims)


def get_frame(buffer):
    """Read-only Frame of a Gst.Buffer, or None. The Frame keeps the buffer alive."""
    p = _lib.dxs_buffer_get_frame_meta(_buffer_addr(buffer))
    return Frame(p, buffer, False) if p else None


def writable_frame(buffer):
    """Writable Frame of a buffer you own (appsrc, tests). Adds the meta if missing.

    Valid until you hand the buffer to someone else (push, return from a probe).
    """
    p = _buffer_addr(buffer)
    if not _gst.gst_mini_object_is_writable(p):
        raise ValueError("buffer is not writable (shared); copy it first")
    f = _lib.dxs_buffer_get_or_add_frame_meta(p)
    _check(f, "get_or_add_frame_meta")
    return Frame(f, buffer, True)


@contextmanager
def writable(info):
    """Make the probe's buffer writable and yield its Frame (meta added if missing).

    Replaces the buffer in info when it is shared, so a Gst.Buffer taken from
    info.get_buffer() before this call refers to the old buffer afterwards.
    """
    pi = _ProbeInfo.from_address(_info_addr(info))
    if not pi.type & _PROBE_TYPE_BUFFER or not pi.data:
        raise TypeError("pad probe does not carry a buffer (use Gst.PadProbeType.BUFFER)")
    buf = _gst.gst_mini_object_make_writable(pi.data)
    pi.data = buf
    f = _lib.dxs_buffer_get_or_add_frame_meta(buf)
    _check(f, "get_or_add_frame_meta")
    frame = Frame(f, None, True)
    try:
        yield frame
    finally:
        frame._p = None
