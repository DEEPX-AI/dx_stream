# DX-Stream 예제

task 하나를 1–16채널로 돌려 결과를 화면에 그린다. 모델은 모두 upstream이 MIT다.
`run_demo.sh`는 3.x처럼 번호 메뉴로 정해진 데모를 고른다.

## 준비

```sh
./setup.sh          # 모델 7개(약 160 MB)와 샘플 영상(약 1.1 GB)을 assets/에 받는다
./setup.sh --force  # 다시 받는다
```

deb는 이 폴더를 `/opt/deepx/stream/examples`에 설치한다. 그 폴더는 root 소유라 일반 사용자로 돌리면 두 스크립트 모두 assets를 `${XDG_DATA_HOME:-~/.local/share}/deepx/dxstream/examples/assets`에 둔다(폴더에 이미 `assets/models`가 있거나 쓸 수 있으면 `assets/`). root로 받으면 `/opt/deepx/stream/examples/assets`에 받으며, deb를 지워도 남으니 직접 지운다.

DX-Stream deb가 설치돼 있어야 한다. 소스 빌드 트리로 돌릴 때는 다음을 먼저 설정한다.

```sh
B=<빌드 디렉터리>
export GST_PLUGIN_PATH=$B/src/core DXS_MODULE_PATH=$B/src/modules \
       DXPP_MODULE_PATH=$B/subprojects/dxpp/src
```

## 실행

인자 없이 실행하면 메뉴가 나온다. 10초 안에 고르지 않으면 0번을 실행한다. 모델이나 샘플 영상이 없으면 `setup.sh`를 먼저 실행한다.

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

- 7번은 샘플 영상 4개를 2x2 격자로 돌린다.
- 8번은 `-i rtsp://...`로 준 URL마다 채널 하나를 만든다. URL을 주지 않으면 입력을 받는다.

```sh
./run_demo.sh                       # 메뉴
./run_demo.sh 3                     # 메뉴 3번을 바로 실행
./run_demo.sh 8 -i rtsp://cam1/stream -i rtsp://cam2/stream
```

task 이름을 주면 채널 수와 입력을 직접 정한다.

```sh
./run_demo.sh det                   # 샘플 영상 1채널
./run_demo.sh pose -n 4             # 같은 영상 4채널, 2x2 격자
./run_demo.sh det -n 2 -i a.mp4 -i rtsp://cam/stream
./run_demo.sh face -i /dev/video0   # 웹캠
./run_demo.sh seg -n 16 --print     # 실행하지 않고 gst-launch-1.0 명령만 출력
./run_demo.sh det -b dxrt           # 추론 backend 지정 (auto, dxrt, vnpu)
```

- `-i`는 파일, `rtsp://`, `/dev/videoN`, `libcamera[:카메라 이름]`을 받는다. 여러 번 주면 채널에 차례로 나눠 준다.
- 카메라 하나는 한 채널에만 줄 수 있다.
- 여러 채널은 `dxinputselector` → `dxinfer` → `dxoutputselector`로 처리한다. 채널마다 `queue`(크기 제한 없음) → `dxscale` → `dxosd`를 거쳐 `compositor`가 1280x720 격자로 합친다. `dxosd`를 축소 뒤에 두어 box 선·글자가 줄지 않는다.
- 화면(`DISPLAY`/`WAYLAND_DISPLAY`)이 없으면 `fakesink`로 돌린다.

## Raspberry Pi 5 카메라 모듈

Pi 카메라 모듈은 `/dev/videoN`이 아니라 libcamera(`libcamerasrc`)로 받는다.

```sh
sudo apt install gstreamer1.0-libcamera
rpicam-hello --list-cameras          # 카메라가 보이는지 확인
gst-inspect-1.0 libcamerasrc
./run_demo.sh det -i libcamera       # 첫 카메라, 1280x720 30 fps
./run_demo.sh det -i libcamera:<이름> # rpicam-hello가 보여 준 카메라 경로(예: /base/.../imx708@1a)
```

- Ctrl+C로 멈춘다.
- 화면이 없으면(SSH) `fakesink`로 돌아 아무것도 찍지 않는다. 처리한 frame 수와 fps를 0.5초마다 찍으려면 다음처럼 돌린다.

```sh
eval "$(./run_demo.sh det -i libcamera --print | sed 's/^gst-launch-1.0/& -v/; s/fakesink/fpsdisplaysink video-sink=fakesink text-overlay=false/')" | grep --line-buffered last-message
```

## Windows

MSI는 `setup.ps1`, `run_demo.ps1`, 이 README를 설치 폴더의 `examples\`(기본 `C:\Program Files\DEEPX\DX-Stream\examples`)에 넣는다. 데모 번호, task, 옵션은 위와 같고 PowerShell 문법을 따른다.

```powershell
$ex = 'C:\Program Files\DEEPX\DX-Stream\examples'
powershell -ExecutionPolicy Bypass -File "$ex\setup.ps1"          # -Force: 다시 받는다
powershell -ExecutionPolicy Bypass -File "$ex\run_demo.ps1"       # 메뉴
powershell -ExecutionPolicy Bypass -File "$ex\run_demo.ps1" 8 -i rtsp://cam1/stream,rtsp://cam2/stream
powershell -ExecutionPolicy Bypass -File "$ex\run_demo.ps1" face -i cam:0   # 웹캠 0번 (mfvideosrc)
powershell -ExecutionPolicy Bypass -File "$ex\run_demo.ps1" seg -n 16 -Print
```

- 입력 여러 개는 `-i a.mp4,rtsp://cam/stream`처럼 쉼표로 잇는다. `--print`는 `-Print`다.
- 웹캠은 `/dev/videoN` 대신 `cam:N`(`mfvideosrc device-index=N`)이다.
- 창 없이 돌리려면 `-NoDisplay`를 준다(`fakesink`).
- 스크립트 폴더에 쓸 수 없으면(Program Files) assets는 `%LOCALAPPDATA%\DEEPX\DX-Stream\examples\assets`에 받는다(`LOCALAPPDATA`가 비어 있으면 임시 폴더 `%TEMP%\DEEPX\...`). 관리자 권한으로 받으면 `examples\assets`에 받으며, MSI를 지워도 이 폴더는 남으니 직접 지운다.
- Windows PowerShell 5.1과 PowerShell 7에서 돈다.

## task

| task | 모델 | upstream (라이선스) | 후처리 `.so` | `postprocess-params` | 전처리 |
|---|---|---|---|---|---|
| cls | `mobilenetv1_224x224` | [osmr/imgclsmob](https://github.com/osmr/imgclsmob) (MIT) | `libdxpp_cls_topk.so` | `labels=imagenet` | `keep-ratio=false` |
| depth | `fastdepth_224x224` | [dwofk/fast-depth](https://github.com/dwofk/fast-depth) (MIT) | `libdxpp_depth_map.so` | | `keep-ratio=false color-format=bgr` |
| seg | `deeplabv3plus_mobilenetv2_512x512` | [VainF/DeepLabV3Plus-Pytorch](https://github.com/VainF/DeepLabV3Plus-Pytorch) (MIT) | `libdxpp_seg_map.so` | | `keep-ratio=false` |
| det | `ssd-mobilenetv2-lite_300x300` | [qfgaohao/pytorch-ssd](https://github.com/qfgaohao/pytorch-ssd) (MIT) | `libdxpp_det_rows.so` | `labels=voc` | `keep-ratio=false` |
| face | `ulfgfd-rfb_240x320` | [Linzaer/Ultra-Light-Fast-Generic-Face-Detector-1MB](https://github.com/Linzaer/Ultra-Light-Fast-Generic-Face-Detector-1MB) (MIT) | `libdxpp_det_rows.so` | `labels=<face>,score_threshold=0.5,nms_threshold=0.3` | `keep-ratio=false color-format=bgr` |
| pose | `centerpose_repvgg-a0_416x416` | [tensorboy/centerpose](https://github.com/tensorboy/centerpose) (MIT) | `libdxpp_pose_center.so` | | `pad-value=0` |
| inst | `yolact_regnet-x800mf_512x512` | [dbolya/yolact](https://github.com/dbolya/yolact) (MIT) | `libdxpp_inst_proto.so` | `labels=coco` | `pad-value=114` |

- 모델은 `https://sdk.deepx.ai/modelzoo/q-lite-dxnn/2_5_0/`에서 받는다. 라이선스는 DX-ModelZoo `MODEL_LICENSES.md` 기준이다.
- 후처리 `.so`는 모델이 아니라 출력 형태(form)별로 나뉜다. 파일 이름만 주면 dxpp 디렉터리(`/opt/deepx/stream/lib/dxpp`, `DXPP_MODULE_PATH`)에서 찾는다.
- 파라미터와 form의 정의는 dxpp `README.md`에 있다.

## 알려진 문제

- inst(yolact)를 `dxvnpudec` device frame과 함께 쓰면 시작할 때 몇 frame이 빠진다. 모델 로드가 길어서 생기며, libdxvnpu decoder가 하류가 막히면 입력을 버리기 때문이다.
