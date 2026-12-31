#!/usr/bin/env bash
# Downloads the example models and sample videos into assets/. --force downloads again.
# assets/ is next to this script, or under ${XDG_DATA_HOME:-~/.local/share}/deepx/dxstream/examples
# when this folder is read-only (deb: /opt/deepx/stream/examples). run_demo.sh uses the same rule.
set -euo pipefail
cd "$(dirname "$0")"
if [ ! -d assets/models ] && [ ! -w . ]; then
  d=${XDG_DATA_HOME:-$HOME/.local/share}/deepx/dxstream/examples
  mkdir -p "$d" && cd "$d"
fi

MODEL_URL=https://sdk.deepx.ai/modelzoo/q-lite-dxnn/2_5_0
VIDEO_URL=https://sdk.deepx.ai/res/video/sample_videos.tar.gz
MODELS="mobilenetv1_224x224 fastdepth_224x224 deeplabv3plus_mobilenetv2_512x512
        ssd-mobilenetv2-lite_300x300 ulfgfd-rfb_240x320 centerpose_repvgg-a0_416x416
        yolact_regnet-x800mf_512x512"

force=0
case "${1:-}" in
  --force) force=1 ;;
  "") ;;
  *) echo "usage: $0 [--force]" >&2; exit 2 ;;
esac

command -v curl >/dev/null || { echo "setup.sh needs curl: sudo apt install curl" >&2; exit 1; }
mkdir -p assets/models assets/videos

for m in $MODELS; do
  f=assets/models/$m.dxnn
  if [ "$force" = 0 ] && [ -s "$f" ]; then continue; fi
  echo "model: $m"
  curl -fL --retry 3 -o "$f.part" "$MODEL_URL/$m.dxnn"
  mv "$f.part" "$f"
done

if [ "$force" = 1 ] || [ -z "$(ls -A assets/videos)" ]; then
  echo "videos: $VIDEO_URL (about 1.1 GB)"
  curl -fL --retry 3 "$VIDEO_URL" | tar -xz -C assets/videos
fi

echo "assets ready in $PWD/assets"
