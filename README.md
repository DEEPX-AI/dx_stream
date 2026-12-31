<div align="center">

# DX-STREAM

**GStreamer elements for building Vision AI pipelines on DEEPX NPUs.**

[![Release](https://img.shields.io/github/v/release/DEEPX-AI/dx_stream)](https://github.com/DEEPX-AI/dx_stream/releases)
[![Docs](https://img.shields.io/badge/docs-Tech%20Docs-blue)](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/DXNN_Streamer_Overview/)

</div>

<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./img/01_02_DX-STREAM_Architecture_Overview-dark.png">
    <img src="./img/01_02_DX-STREAM_Architecture_Overview.png" width="700" alt="DX-STREAM architecture">
  </picture>
</div>

DX-STREAM is the GStreamer plugin of the DXNN® SDK. It runs `.dxnn` models from
[DX-ModelZoo](https://developer.deepx.ai/modelzoo/) or [DX-COM](https://github.com/DEEPX-AI/dx-compiler) on a
DEEPX NPU through [DX-RT](https://github.com/DEEPX-AI/dx_rt) or on the DX-H1 V-NPU, inside a standard
`gst-launch-1.0` pipeline. Most models need only element properties and a built-in post-processing library;
custom libraries cover the rest.

> **4.0 is not compatible with 3.x.** Elements, properties, the metadata API and the install layout changed →
> [Migration Guide](docs/source/docs/Migration_Guide.md), [Release Notes](./RELEASE_NOTES.md).

- **One inference element** — `dxinfer` does pre-processing, inference and post-processing; plus tracking (`dxtracker`), overlay (`dxosd`), scaling (`dxscale`) and color conversion (`dxconvert`).
- **Multi-stream** — `dxinputselector` and `dxoutputselector` run many streams, even with different resolutions, through one inference chain.
- **Secondary inference** — cascade models on detected objects in the same pipeline.
- **Messaging** — `dxmsgconv` (built-in JSON) and `dxmsgbroker` send results to MQTT or Kafka.
- **C API and custom libraries** — read results in your application (C or Python), and plug in your own pre-processing, post-processing and message conversion.

## What You Need

| | |
|---|---|
| **Arch** | x86_64, aarch64 |
| **OS** | Debian package: Ubuntu 20.04 / 22.04 (amd64, arm64). Source build also verified on Ubuntu 24.04 and Debian 13 (amd64). Windows x64 |
| **Memory** | 8 GB RAM (16 GB recommended) |
| **Inference** | DX-RT (`dxrt-v2`) with the NPU driver, and/or DX-VNPU (`libdxvnpu`); installed separately |
| **Libraries** | GStreamer 1.16 or later (installed with the package) |

## Quick Start

Install the NPU driver and DX-RT (or DX-VNPU) first. Then install the package from the release page and run the demo
from the source repository:

```bash
sudo apt install ./dxstream_*_$(dpkg --print-architecture).deb
gst-inspect-1.0 dxstream       # dxinfer, dxtracker, dxosd, ...
git clone https://github.com/DEEPX-AI/dx_stream.git && cd dx_stream/examples
./setup.sh                     # sample models and videos
./run_demo.sh                  # pick a demo from the menu
```

`run_demo.sh` offers object detection, face detection, pose, instance segmentation, semantic segmentation,
depth, classification and multi-channel detection (files and RTSP). With no input, it runs the first demo after
10 seconds. `./run_demo.sh det --print` prints the pipeline it runs.

To build from source instead:

```bash
scripts/install_build_deps.sh && scripts/install_runtime_deps.sh
scripts/build.sh --install
```

## Write a Pipeline

```bash
gst-launch-1.0 filesrc location=video.mp4 ! decodebin ! videoconvert ! video/x-raw,format=NV12 ! \
    dxinfer model-path=examples/assets/models/ssd-mobilenetv2-lite_300x300.dxnn keep-ratio=false \
            library-file-path=libdxpp_det_rows.so postprocess-params=labels=voc ! \
    dxtracker ! dxosd ! videoconvert ! autovideosink sync=false
```

| Pipeline | Guide |
|---|---|
| Single stream, tracking | [Single Stream](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/05_01_Single-Stream/) |
| Multi stream, RTSP | [Multi Stream](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/05_02_Multi-Stream/) |
| Secondary inference | [Secondary Inference](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/05_03_Secondary-Inference/) |
| Message broker | [MsgBroker](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/05_04_MsgBroker/) |

To use your own model, post-processing or read results in your application → [Writing Your Own Application](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/Writing_Your_Own_Application/)

<details>
<summary><b>Elements</b></summary>

| Element | Role |
|---|---|
| [DxInfer](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_02_DxInfer/) | Pre-processes, runs the model on the NPU, decodes the output |
| [DxTracker](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_04_DxTracker/) | Tracks objects across frames |
| [DxOsd](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_05_DxOsd/) | Draws results on frames |
| [DxGather](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_06_DxGather/) | Merges branches of one stream |
| [DxInputSelector](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_07_DxInputSelector/) | Merges input streams |
| [DxOutputSelector](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_08_DxOutputSelector/) | Splits results back per stream |
| [DxMsgConv](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_10_DxMsgConv/) | Converts results to messages |
| [DxMsgBroker](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_11_DxMsgBroker/) | Sends messages to a broker |
| [DxScale](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_12_DxScale/) | Scales frames |
| [DxConvert](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_13_DxConvert/) | Converts color formats |
| [DxVnpuDec](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_14_DxVnpuDec/) | Decodes video on the DX-H1 V-NPU |
| [DxVnpuEnc](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_15_DxVnpuEnc/) | Encodes video on the DX-H1 V-NPU |

`DxPreprocess`, `DxPostprocess`, `DxRate` and `DxVnpuOverlay` of 3.x were removed.
Multi-stream pipelines use the `application/x-dxvideoraw` caps between the selectors →
[Multi-Stream Domain](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/03_00_Multi_Stream_Domain/)

</details>

<details>
<summary><b>Build Options</b></summary>

```bash
scripts/build.sh                   # configure and compile in build/
scripts/build.sh --debug           # debug build in build-debug/
scripts/build.sh --clean           # rebuild from scratch
scripts/build.sh --test            # unit tests
scripts/build.sh -Dvnpu=disabled   # meson options: dxrt, vnpu, gles, rga
scripts/build.sh --install         # install to /opt/deepx/stream and the GStreamer plugin dir
scripts/build.sh --uninstall       # remove what --install installed
```

Details → [Installation](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/DX-STREAM_Installation/)

</details>

<details>
<summary><b>Windows, arm64 boards</b></summary>

Windows x64: MSI package, or build with Visual Studio 2022 →
[Build on Windows](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/Appendix_Build_on_Windows/)

Rock 5B+, Orange Pi 5 Plus → [arm64 Boards](docs/source/docs/Appendix_Build_on_arm64.md)
(on Ubuntu 20.04 arm64, VNPU needs a `libdxvnpu` rebuilt for 20.04)

</details>

## Documentation & Support

- Guides and reference: **[DX-STREAM Tech Docs](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/DXNN_Streamer_Overview/)** · [Troubleshooting](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/Troubleshooting_and_FAQ/) · [Debugging Guide](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/Debugging_Guide/) · [Release Notes](./RELEASE_NOTES.md)
- Build pipelines with AI coding agents → [Agent-Driven Development](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/DX-STREAM_Agent_Driven_Development/)
- For technical questions, please ask in the DEEPX Developer Community: https://community.deepx.ai/c/support/5

## License

See [LICENSE](./LICENSE) for terms of use.

The demo models in `examples/` come from MIT-licensed upstream projects (see `examples/README.md`). Check the
license of every model you deploy →
[Third-Party Sample Model Licenses](https://developer.deepx.ai/tech-docs/DXNN-SDK/DX-STREAM/Appendix_Third_Party_Model_Licenses/)

Copyright © DEEPX Co., Ltd.
