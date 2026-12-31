#!/usr/bin/env bash
# Runs a DX-Stream demo from the menu, or one task on 1-16 channels. See README.md.
# shellcheck disable=SC2054,SC2191  # gst-launch tokens, not array syntax
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
# same rule as setup.sh: a read-only examples folder keeps its assets under XDG_DATA_HOME
D=$HERE
[ -d "$D/assets/models" ] || [ -w "$D" ] || D=${XDG_DATA_HOME:-$HOME/.local/share}/deepx/dxstream/examples
MODELS=$D/assets/models
VIDEOS=$D/assets/videos
TASKS="cls depth seg det face pose inst"
W=1280 H=720

# task | channels (rtsp: one per URL) | title
MENU=(
  "det|1|Object Detection (SSD-MobileNetV2-Lite)"
  "face|1|Face Detection (ULFGFD-RFB)"
  "pose|1|Pose Estimation (CenterPose RepVGG-A0)"
  "inst|1|Instance Segmentation (YOLACT RegNetX-800MF)"
  "seg|1|Semantic Segmentation (DeepLabV3+ MobileNetV2)"
  "depth|1|Depth Estimation (FastDepth)"
  "cls|1|Classification (MobileNetV1)"
  "det|4|Multi-Channel Object Detection"
  "det|rtsp|Multi-Channel Object Detection (RTSP)"
)
MULTI_VIDEOS=(cctv-city-road.mov blackbox-city-road.mp4 cctv-city-road2.mov blackbox-city-road2.mov)

usage() {
  cat <<EOF
usage: $(basename "$0") [DEMO | TASK] [-n N] [-i INPUT]... [-b BACKEND] [--print]
  DEMO        menu number 0-$((${#MENU[@]} - 1)) (none: menu, 0 after 10 s)
  TASK        $TASKS
  -n N        channels, 1-16 (default 1)
  -i INPUT    video file, rtsp://..., /dev/videoN, or libcamera[:CAMERA-NAME]
              (Pi camera module, libcamerasrc); repeat for more.
              Inputs go to the channels in turn. Default: the task's sample video.
  -b BACKEND  dxinfer infer-backend: auto (default), dxrt, vnpu
  --print     print the gst-launch-1.0 command instead of running it
EOF
}

die() { echo "$(basename "$0"): $*" >&2; exit 1; }

# model | postprocess library | postprocess-params | dxinfer properties | sample video
cfg() {
  case $1 in
    cls)   echo "mobilenetv1_224x224|libdxpp_cls_topk.so|labels=imagenet|keep-ratio=false|dogs.mp4" ;;
    depth) echo "fastdepth_224x224|libdxpp_depth_map.so||keep-ratio=false color-format=bgr|blackbox-city-road.mp4" ;;
    seg)   echo "deeplabv3plus_mobilenetv2_512x512|libdxpp_seg_map.so||keep-ratio=false|cctv-city-road.mov" ;;
    det)   echo "ssd-mobilenetv2-lite_300x300|libdxpp_det_rows.so|labels=voc|keep-ratio=false|cctv-city-road.mov" ;;
    face)  echo "ulfgfd-rfb_240x320|libdxpp_det_rows.so|labels=<face>,score_threshold=0.5,nms_threshold=0.3|keep-ratio=false color-format=bgr|dance-group.mov" ;;
    pose)  echo "centerpose_repvgg-a0_416x416|libdxpp_pose_center.so||pad-value=0|dance-group.mov" ;;
    inst)  echo "yolact_regnet-x800mf_512x512|libdxpp_inst_proto.so|labels=coco|pad-value=114|blackbox-city-road2.mov" ;;
    *) return 1 ;;
  esac
}

preset() {
  if ! [[ $1 =~ ^[0-9]+$ ]] || [ "$1" -ge ${#MENU[@]} ]; then
    die "unknown demo '$1' (0-$((${#MENU[@]} - 1)))"
  fi
  local ch title
  IFS='|' read -r task ch title <<<"${MENU[$1]}"
  echo "$1: $title" >&2
  case $ch in
    rtsp)
      [ ${#inputs[@]} -gt 0 ] || read -r -p "RTSP URLs (space separated): " -a inputs || echo
      [ ${#inputs[@]} -gt 0 ] || die "demo $1 needs RTSP URLs: -i rtsp://..."
      for in in "${inputs[@]}"; do
        [[ $in == rtsp://?* || $in == rtsps://?* ]] || die "$in is not an rtsp:// URL"
      done
      n=${n:-${#inputs[@]}} ;;
    1) ;;
    *)
      n=${n:-$ch}
      if [ ${#inputs[@]} -eq 0 ]; then
        for v in "${MULTI_VIDEOS[@]}"; do inputs+=("$VIDEOS/$v"); done
      fi ;;
  esac
}

task="" n="" backend=auto print=0 inputs=()
while [ $# -gt 0 ]; do
  case $1 in
    -n) [ $# -ge 2 ] || die "-n needs a number"; n=$2; shift 2 ;;
    -i) [ $# -ge 2 ] || die "-i needs an input"; inputs+=("$2"); shift 2 ;;
    -b) [ $# -ge 2 ] || die "-b needs a backend"; backend=$2; shift 2 ;;
    --print) print=1; shift ;;
    -h|--help) usage; exit 0 ;;
    -*) usage >&2; exit 2 ;;
    *) [ -z "$task" ] || { usage >&2; exit 2; }; task=$1; shift ;;
  esac
done

if [ -z "$task" ]; then
  for i in "${!MENU[@]}"; do echo "$i: ${MENU[i]##*|}"; done
  read -r -t 10 -p "which AI demo do you want to run:(timeout:10s, default:0) " task || echo
  task=${task:-0}
fi
[[ ! $task =~ ^[0-9]+$ ]] || preset "$task"
n=${n:-1}
if ! [[ $n =~ ^[1-9][0-9]*$ ]] || [ "$n" -gt 16 ]; then die "-n must be 1-16"; fi
cfg "$task" >/dev/null || die "unknown task '$task' (tasks: $TASKS)"
IFS='|' read -r model lib params props video <<<"$(cfg "$task")"
read -r -a props <<<"$props"
[ ${#inputs[@]} -gt 0 ] || inputs=("$VIDEOS/$video")

if [ "$print" = 0 ]; then
  gst-inspect-1.0 dxinfer >/dev/null 2>&1 ||
    die "GStreamer can't find dxinfer: install DX-Stream or set GST_PLUGIN_PATH"
  missing() {
    [ -s "$MODELS/$model.dxnn" ] || return 0
    for in in "${inputs[@]}"; do
      [[ $in != "$VIDEOS"/* || -e $in ]] || return 0
    done
    return 1
  }
  if missing; then
    echo "models or sample videos missing: running setup.sh" >&2
    "$HERE/setup.sh"
    ! missing || die "assets still missing after setup.sh"
  fi
  for in in "${inputs[@]}"; do
    case $in in
      rtsp://* | rtsps://* | "$VIDEOS"/*) ;;
      libcamera | libcamera:*)
        gst-inspect-1.0 libcamerasrc >/dev/null 2>&1 ||
          die "GStreamer can't find libcamerasrc: sudo apt install gstreamer1.0-libcamera" ;;
      *) [ -e "$in" ] || die "$in not found" ;;
    esac
  done
fi

# a camera can feed one channel only
used=" "
for ((i = 0; i < n; i++)); do
  in=${inputs[i % ${#inputs[@]}]}
  case $in in
    /dev/video* | libcamera | libcamera:*)
      [[ $used != *" $in "* ]] || die "$in would feed two channels: give one -i per channel"
      used+="$in " ;;
  esac
done

P=()
add_src() {
  case $1 in
    rtsp://* | rtsps://*) P+=(uridecodebin "uri=$1") ;;
    /dev/video*) P+=(v4l2src "device=$1" '!' decodebin) ;;
    # format must be set: without it libcamerasrc picks a raw Bayer stream (not-negotiated)
    libcamera) P+=(libcamerasrc '!' "video/x-raw,format=NV12,width=$W,height=$H,framerate=30/1"); return ;;
    libcamera:*) P+=(libcamerasrc "camera-name=${1#libcamera:}" '!' "video/x-raw,format=NV12,width=$W,height=$H,framerate=30/1"); return ;;
    *) P+=(filesrc "location=$1" '!' decodebin) ;;
  esac
  P+=('!' videoconvert '!' video/x-raw,format=NV12)
}

infer=(dxinfer "model-path=$MODELS/$model.dxnn" "library-file-path=$lib" "${props[@]}")
[ "$backend" = auto ] || infer+=("infer-backend=$backend")
[ -z "$params" ] || infer+=("postprocess-params=$params")
if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
  sink=(fpsdisplaysink sync=false)
else
  sink=(fakesink sync=false)
fi

if [ "$n" = 1 ]; then
  add_src "${inputs[0]}"
  P+=('!' "${infer[@]}" '!' dxosd '!' videoconvert '!' "${sink[@]}")
else
  cols=1
  while [ $((cols * cols)) -lt "$n" ]; do cols=$((cols + 1)); done
  rows=$(((n + cols - 1) / cols))
  w=$((W / cols / 2 * 2)) h=$((H / rows / 2 * 2))
  P+=(dxinputselector name=in '!' "${infer[@]}" '!' dxoutputselector name=out)
  P+=(compositor name=mix background=black)
  for ((i = 0; i < n; i++)); do
    # shellcheck disable=SC2017  # row index, not a fraction
    P+=("sink_$i::xpos=$((i % cols * w))" "sink_$i::ypos=$((i / cols * h))")
  done
  P+=('!' "video/x-raw,width=$W,height=$H" '!' videoconvert '!' "${sink[@]}")
  # one selector thread feeds every channel: a full queue would block it while compositor waits on another
  for ((i = 0; i < n; i++)); do
    add_src "${inputs[i % ${#inputs[@]}]}"
    P+=('!' "in.sink_$i" "out.src_$i" '!' queue max-size-buffers=0 max-size-bytes=0 max-size-time=0 '!' dxscale "width=$w" "height=$h" '!' dxosd '!' "mix.sink_$i")
  done
fi

if [ "$print" = 1 ]; then
  line=gst-launch-1.0
  for t in "${P[@]}"; do
    if [ "$t" = '!' ] || [[ $t =~ ^[][A-Za-z0-9_./:=,+@%-]+$ ]]; then
      line+=" $t"
    elif [[ $t != *\'* ]]; then
      line+=" '$t'"
    else
      line+=" $(printf %q "$t")"
    fi
  done
  echo "$line"
  exit 0
fi

echo "$task: $model + $lib, $n channel(s)" >&2
exec gst-launch-1.0 "${P[@]}"
