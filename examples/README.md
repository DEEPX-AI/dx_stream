# DX-Stream Examples

Runs one task on 1–16 channels and draws the results on screen. All models are MIT upstream.
`run_demo.sh` picks a fixed demo from a numbered menu, as in 3.x.

## Setup

```sh
./setup.sh          # downloads 7 models (about 160 MB) and sample videos (about 1.1 GB) into assets/
./setup.sh --force  # downloads them again
```

The deb installs this folder in `/opt/deepx/stream/examples`. That folder is owned by root, so when run as a normal user both scripts put the assets in `${XDG_DATA_HOME:-~/.local/share}/deepx/dxstream/examples/assets` (`assets/` if the folder already has `assets/models` or is writable). When run as root they download into `/opt/deepx/stream/examples/assets`, which stays after the deb is removed; delete it yourself.

The DX-Stream deb must be installed. To run from a source build tree, set the following first.

```sh
B=<build directory>
export GST_PLUGIN_PATH=$B/src/core DXS_MODULE_PATH=$B/src/modules \
       DXPP_MODULE_PATH=$B/subprojects/dxpp/src
```

## Run

Run without arguments to get the menu. If nothing is chosen within 10 seconds, demo 0 runs. If the models or sample videos are missing, run `setup.sh` first.

```text
0: Object Detection (SSD-MobileNetV2-Lite)
1: Face Detection (ULFGFD-RFB)
2: Pose Estimation (CenterPose RepVGG-A0)
3: Instance Segmentation (YOLACT RegNetX-800MF)
4: Semantic Segmentation (DeepLabV3+ MobileNetV2)
5: Depth Estimation (FastDepth)
6: Classification (MobileNetV1)
7: Multi-Channel Object Detection
8: Multi-Channel Object Detection (RTSP)
```

- Demo 7 runs 4 sample videos in a 2x2 grid.
- Demo 8 makes one channel for each URL given with `-i rtsp://...`. Without a URL it asks for one.

```sh
./run_demo.sh                       # menu
./run_demo.sh 3                     # run menu item 3 directly
./run_demo.sh 8 -i rtsp://cam1/stream -i rtsp://cam2/stream
```

Give a task name to set the channel count and inputs yourself.

```sh
./run_demo.sh det                   # sample video, 1 channel
./run_demo.sh pose -n 4             # same video on 4 channels, 2x2 grid
./run_demo.sh det -n 2 -i a.mp4 -i rtsp://cam/stream
./run_demo.sh face -i /dev/video0   # webcam
./run_demo.sh seg -n 16 --print     # print the gst-launch-1.0 command without running it
./run_demo.sh det -b dxrt           # inference backend (auto, dxrt, vnpu)
```

- `-i` takes a file, `rtsp://`, `/dev/videoN` or `libcamera[:camera name]`. Given several times, the inputs are spread over the channels in order.
- One camera can feed only one channel.
- Multiple channels go through `dxinputselector` → `dxinfer` → `dxoutputselector`. Each channel goes through `queue` (no size limit) → `dxscale` → `dxosd`, and `compositor` merges them into a 1280x720 grid. `dxosd` comes after the downscale so box lines and text do not shrink.
- Without a display (`DISPLAY`/`WAYLAND_DISPLAY`) it runs with `fakesink`.

## Raspberry Pi 5 camera module

A Pi camera module is read through libcamera (`libcamerasrc`), not `/dev/videoN`.

```sh
sudo apt install gstreamer1.0-libcamera
rpicam-hello --list-cameras          # check that the camera is seen
gst-inspect-1.0 libcamerasrc
./run_demo.sh det -i libcamera       # first camera, 1280x720 30 fps
./run_demo.sh det -i libcamera:<name> # camera path shown by rpicam-hello (e.g. /base/.../imx708@1a)
```

- Stop with Ctrl+C.
- Without a display (SSH) it runs with `fakesink` and prints nothing. To print the processed frame count and fps every 0.5 s, run it as follows.

```sh
eval "$(./run_demo.sh det -i libcamera --print | sed 's/^gst-launch-1.0/& -v/; s/fakesink/fpsdisplaysink video-sink=fakesink text-overlay=false/')" | grep --line-buffered last-message
```

## Windows

The MSI puts `setup.ps1`, `run_demo.ps1` and this README in `examples\` of the install folder (default `C:\Program Files\DEEPX\DX-Stream\examples`). Demo numbers, tasks and options are the same as above, in PowerShell syntax.

```powershell
$ex = 'C:\Program Files\DEEPX\DX-Stream\examples'
powershell -ExecutionPolicy Bypass -File "$ex\setup.ps1"          # -Force: download again
powershell -ExecutionPolicy Bypass -File "$ex\run_demo.ps1"       # menu
powershell -ExecutionPolicy Bypass -File "$ex\run_demo.ps1" 8 -i rtsp://cam1/stream,rtsp://cam2/stream
powershell -ExecutionPolicy Bypass -File "$ex\run_demo.ps1" face -i cam:0   # webcam 0 (mfvideosrc)
powershell -ExecutionPolicy Bypass -File "$ex\run_demo.ps1" seg -n 16 -Print
```

- Join several inputs with commas, as in `-i a.mp4,rtsp://cam/stream`. `--print` is `-Print`.
- A webcam is `cam:N` (`mfvideosrc device-index=N`) instead of `/dev/videoN`.
- To run without a window, give `-NoDisplay` (`fakesink`).
- If the script folder is not writable (Program Files), the assets go to `%LOCALAPPDATA%\DEEPX\DX-Stream\examples\assets` (the temp folder `%TEMP%\DEEPX\...` if `LOCALAPPDATA` is empty). When run as administrator they go to `examples\assets`, which stays after the MSI is removed; delete it yourself.
- Runs on Windows PowerShell 5.1 and PowerShell 7.

## task

| task | model | upstream (license) | postprocess `.so` | `postprocess-params` | preprocess |
|---|---|---|---|---|---|
| cls | `mobilenetv1_224x224` | [osmr/imgclsmob](https://github.com/osmr/imgclsmob) (MIT) | `libdxpp_cls_topk.so` | `labels=imagenet` | `keep-ratio=false` |
| depth | `fastdepth_224x224` | [dwofk/fast-depth](https://github.com/dwofk/fast-depth) (MIT) | `libdxpp_depth_map.so` | | `keep-ratio=false color-format=bgr` |
| seg | `deeplabv3plus_mobilenetv2_512x512` | [VainF/DeepLabV3Plus-Pytorch](https://github.com/VainF/DeepLabV3Plus-Pytorch) (MIT) | `libdxpp_seg_map.so` | | `keep-ratio=false` |
| det | `ssd-mobilenetv2-lite_300x300` | [qfgaohao/pytorch-ssd](https://github.com/qfgaohao/pytorch-ssd) (MIT) | `libdxpp_det_rows.so` | `labels=voc` | `keep-ratio=false` |
| face | `ulfgfd-rfb_240x320` | [Linzaer/Ultra-Light-Fast-Generic-Face-Detector-1MB](https://github.com/Linzaer/Ultra-Light-Fast-Generic-Face-Detector-1MB) (MIT) | `libdxpp_det_rows.so` | `labels=<face>,score_threshold=0.5,nms_threshold=0.3` | `keep-ratio=false color-format=bgr` |
| pose | `centerpose_repvgg-a0_416x416` | [tensorboy/centerpose](https://github.com/tensorboy/centerpose) (MIT) | `libdxpp_pose_center.so` | | `pad-value=0` |
| inst | `yolact_regnet-x800mf_512x512` | [dbolya/yolact](https://github.com/dbolya/yolact) (MIT) | `libdxpp_inst_proto.so` | `labels=coco` | `pad-value=114` |

- Models are downloaded from `https://sdk.deepx.ai/modelzoo/q-lite-dxnn/2_5_0/`. Licenses follow DX-ModelZoo `MODEL_LICENSES.md`.
- Postprocess `.so` files are split by output shape (form), not by model. Given only a file name, it is looked up in the dxpp directory (`/opt/deepx/stream/lib/dxpp`, `DXPP_MODULE_PATH`).
- Parameters and forms are defined in the dxpp `README.md`.

## Known issues

- inst (yolact) with `dxvnpudec` device frames drops a few frames at startup. Model loading takes long, and the libdxvnpu decoder drops input when downstream is blocked.
