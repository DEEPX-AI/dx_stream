#!/usr/bin/env python3
"""Read and edit DX-Stream metadata in pad probes.

  python3 probe_example.py                 # no NPU: fake detections, then dxscale
  python3 probe_example.py "PIPELINE"      # your pipeline with an element named "probe"

e.g. "urisourcebin uri=file:///path/video.mp4 ! decodebin ! dxinfer model-path=ssd.dxnn
      library-file-path=libdxpp_det_rows.so ! identity name=probe ! fakesink"
"""
import sys

import gi

gi.require_version("Gst", "1.0")
from gi.repository import Gst  # noqa: E402

import pydxstream as dxs  # noqa: E402

DEMO = ("videotestsrc num-buffers=3 ! video/x-raw,width=640,height=480 ! identity name=fake "
        "! dxscale width=320 height=240 ! identity name=probe ! fakesink")
MIN_CONFIDENCE = 0.5


def fake_detector(pad, info):
    """Stands in for dxinfer in the demo pipeline."""
    with dxs.writable(info) as frame:
        frame.add_object(box=(100, 100, 300, 400), confidence=0.9, label=0, label_name="person")
        frame.add_object(box=(400, 50, 500, 150), confidence=0.3, label=2, label_name="car")
    return Gst.PadProbeReturn.OK


def drop_low_confidence(pad, info):
    with dxs.writable(info) as frame:
        for obj in frame.objects:  # snapshot list: removing inside the loop is safe
            if obj.confidence < MIN_CONFIDENCE:
                frame.remove_object(obj)
        frame.add_user_bytes(1001, b"checked")

    buf = info.get_buffer()  # take the buffer after writable(): it may have been replaced
    frame = dxs.get_frame(buf)
    print("pts=%s %r user=%s" % (buf.pts, frame, frame.get_user_bytes(1001)))
    for obj in frame.objects:
        print("  ", obj.label_name, obj)
    return Gst.PadProbeReturn.OK


def main():
    Gst.init(None)
    pipeline = Gst.parse_launch(sys.argv[1] if len(sys.argv) > 1 else DEMO)
    fake = pipeline.get_by_name("fake")
    if fake:
        fake.get_static_pad("src").add_probe(Gst.PadProbeType.BUFFER, fake_detector)
    probe = pipeline.get_by_name("probe")
    if not probe:
        sys.exit("pipeline needs an element named 'probe'")
    probe.get_static_pad("src").add_probe(Gst.PadProbeType.BUFFER, drop_low_confidence)

    pipeline.set_state(Gst.State.PLAYING)
    msg = pipeline.get_bus().timed_pop_filtered(
        Gst.CLOCK_TIME_NONE, Gst.MessageType.EOS | Gst.MessageType.ERROR)
    pipeline.set_state(Gst.State.NULL)
    if msg.type == Gst.MessageType.ERROR:
        sys.exit("error: %s" % msg.parse_error()[0].message)


if __name__ == "__main__":
    main()
