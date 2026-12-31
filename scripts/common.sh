# Helpers for scripts/install_*_deps.sh (sourced, POSIX sh).
# shellcheck shell=sh disable=SC2034

die() { echo "$(basename "$0"): $*" >&2; exit 1; }
warn() { echo "$(basename "$0"): warning: $*" >&2; }

SUDO=
[ "$(id -u)" = 0 ] || SUDO=sudo

command -v apt-get >/dev/null || die "apt-get not found; install the Build-Depends of debian/control by hand"
. /etc/os-release
OS="$ID:$VERSION_ID"
ARCH=$(dpkg --print-architecture)
case "$OS" in
  ubuntu:20.04|ubuntu:22.04|ubuntu:24.04|debian:13) ;;
  *) warn "$OS is not tested (Ubuntu 20.04/22.04/24.04, Debian 13); trying anyway" ;;
esac

apt_update() { $SUDO apt-get update -qq; }
apt_install() { $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends "$@"; }
apt_has() { apt-cache policy "$1" 2>/dev/null | grep -q '^ *Candidate: [^(]'; }

# $1 = build|runtime
check_deepx() {
  if [ "$1" = build ]; then
    [ -e /opt/deepx/runtime/lib/libdxrt_v2.so ] && [ -d /opt/deepx/runtime/include/dxrt_v2 ] && dxrt=1 || dxrt=0
    pkg-config --exists dxvnpu 2>/dev/null && vnpu=1 || vnpu=0
  else
    ls /opt/deepx/runtime/lib/libdxrt_v2.so.* >/dev/null 2>&1 && dxrt=1 || dxrt=0
    ldconfig -p | grep -q 'libdxvnpu\.so' && vnpu=1 || vnpu=0
  fi
  [ $dxrt = 1 ] || warn "DX-RT v2 not found (/opt/deepx/runtime): install the dxrt-v2 deb from DEEPX; without it the DX-RT backend is unavailable"
  [ $vnpu = 1 ] || warn "DX-VNPU not found: install libdxvnpu from the DX-VNPU release; without it the VNPU backend and dxvnpudec/dxvnpuenc are unavailable"
}
