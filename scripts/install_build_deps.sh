#!/bin/sh
# Install what scripts/build.sh needs (apt, plus pip meson where apt's is < 1.0).
# Ubuntu 20.04/22.04/24.04, Debian 13; amd64, arm64.
# DX-RT v2 and DX-VNPU are not in public apt repos: checked and reported only.
# For running a source build, also run scripts/install_runtime_deps.sh.
# Usage: scripts/install_build_deps.sh [--deb]
#   --deb           also install debhelper and dpkg-dev for scripts/internal/package.sh deb
#                   (DX-RT v2 and libdxvnpu, also needed for the deb, are not installed here)
#   DXS_LIBRGA_DIR  arm64 only: an airockchip/librga checkout; its prebuilt is packaged and
#                   installed as librga-dev (for distributions without one in apt, e.g. Ubuntu 20.04)
set -eu
# shellcheck source=scripts/common.sh
. "$(dirname "$0")/common.sh"

DEB=0
for a; do
  case $a in
    --deb) DEB=1 ;;
    -h|--help) sed -n '2,10p' "$0" | cut -c3-; exit 0 ;;
    *) die "unknown option $a (see --help)" ;;
  esac
done

PKGS="build-essential pkg-config cmake ninja-build git ca-certificates gstreamer1.0-tools
  libglib2.0-dev libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
  libeigen3-dev nlohmann-json3-dev libmosquitto-dev librdkafka-dev libhiredis-dev
  libegl-dev libgles-dev"

meson_ok() {
  command -v meson >/dev/null && [ "$(printf '1.0\n%s\n' "$(meson --version)" | sort -V | head -1)" = 1.0 ]
}

apt_update
if [ "$ARCH" = arm64 ]; then
  [ "$OS" = ubuntu:20.04 ] && PKGS="$PKGS gcc-10 g++-10"
  if [ -n "${DXS_LIBRGA_DIR:-}" ]; then :
  elif apt_has librga-dev; then PKGS="$PKGS librga-dev"
  else warn "librga-dev not in apt: dxs-rga (RK3588 RGA) will be skipped (see DXS_LIBRGA_DIR)"; fi
fi
# some vendor images carry a libgbm1 newer than their libgbm-dev candidate: match it, do not downgrade
gbm=libgbm-dev
if v=$(dpkg-query -W -f='${Version}' libgbm1 2>/dev/null) && apt-cache madison libgbm-dev | grep -qF "| $v |"; then
  gbm=libgbm-dev=$v
fi
PKGS="$PKGS $gbm"
[ $DEB = 1 ] && PKGS="$PKGS debhelper dpkg-dev"
case "$OS" in
  ubuntu:20.04|ubuntu:22.04) meson_ok || PKGS="$PKGS python3-pip" ;;
  *) meson_ok || PKGS="$PKGS meson" ;;
esac

# shellcheck disable=SC2086
apt_install $PKGS

if [ "$ARCH" = arm64 ] && [ -n "${DXS_LIBRGA_DIR:-}" ]; then
  r=$DXS_LIBRGA_DIR so=$DXS_LIBRGA_DIR/libs/Linux/gcc-aarch64/librga.so
  for f in "$r/include/im2d_version.h" "$so"; do [ -f "$f" ] || die "DXS_LIBRGA_DIR: $f missing (not an airockchip/librga checkout?)"; done
  v=$(sed -n 's/^#define RGA_API_\(MAJOR\|MINOR\|REVISION\)_VERSION *//p' "$r/include/im2d_version.h" | paste -sd.)
  d=$(mktemp -d) lib=/usr/lib/aarch64-linux-gnu
  mkdir -p "$d/pkg/DEBIAN" "$d/pkg/usr/include/rga" "$d/pkg$lib/pkgconfig"
  cp "$r"/include/* "$d/pkg/usr/include/rga/"
  cp "$so" "$d/pkg$lib/"
  # shellcheck disable=SC2016
  printf '%s\n' "prefix=/usr" "libdir=$lib" "includedir=/usr/include" "" "Name: librga" \
    "Description: airockchip/librga prebuilt" "Version: $v" 'Libs: -L${libdir} -lrga' 'Cflags: -I${includedir}/rga' \
    >"$d/pkg$lib/pkgconfig/librga.pc"
  printf '%s\n' "Package: librga-dev" "Version: $v" "Architecture: arm64" "Maintainer: DX-Stream build" \
    "Description: airockchip/librga prebuilt (from scripts/install_build_deps.sh)" >"$d/pkg/DEBIAN/control"
  dpkg-deb -b --root-owner-group "$d/pkg" "$d/librga-dev.deb" >/dev/null
  $SUDO dpkg -i "$d/librga-dev.deb"
  rm -rf "$d"
fi

if ! meson_ok; then
  # apt meson is 0.5x/0.6x here; 1.12+ needs Python 3.10. System-wide so `sudo meson install` finds it.
  $SUDO ${SUDO:+-H} pip3 install -q 'meson>=1.0,<1.12'
  hash -r
  meson_ok || die "meson >= 1.0 still not on PATH (pip installed to $(python3 -m site --user-base 2>/dev/null)/bin?)"
fi

check_deepx build
echo "build dependencies installed (meson $(meson --version)). Next: scripts/build.sh"
