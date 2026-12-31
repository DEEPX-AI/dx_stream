#!/bin/sh
# Install the libraries a source-built DX-Stream (scripts/build.sh --install) needs at run time.
# Not needed with the deb: apt resolves its dependencies.
# DX-RT v2 and DX-VNPU are not in public apt repos: checked and reported only.
set -eu
# shellcheck source=scripts/common.sh
. "$(dirname "$0")/common.sh"

PKGS="libgstreamer1.0-0 gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-tools
  libmosquitto1 librdkafka1 libegl1 libgles2 libgbm1"

apt_update
# hiredis soname differs per release (20.04/22.04: 0.14, 24.04: 1.1.0)
for p in libhiredis1.1.0 libhiredis0.14; do
  if apt_has $p; then PKGS="$PKGS $p"; break; fi
done
if [ "$ARCH" = arm64 ]; then
  if apt_has librga2; then PKGS="$PKGS librga2"
  else warn "librga2 not in apt: the RGA preprocessor (RK3588) is unavailable"; fi
fi

# shellcheck disable=SC2086
apt_install $PKGS

check_deepx runtime
echo "runtime dependencies installed"
