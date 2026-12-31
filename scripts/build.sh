#!/bin/sh
# Build DX-Stream from this checkout. Run scripts/install_build_deps.sh first.
# Usage: scripts/build.sh [--debug] [--clean] [--test|--build-tests] [--prefix DIR] [-D<option>=<value>]... [--install] [--uninstall]
#   (none)        configure (first run) and compile in build/
#   --debug       debug build in build-debug/
#   --clean       delete the build directory first
#   --test        build and run the unit tests (some need an NPU)
#   --build-tests build the unit tests without running them
#   --prefix DIR  install to DIR, plugins to DIR/lib/gstreamer-1.0 (kept in the build directory);
#                 -Dprefix=DIR does the same and wins, -Dplugindir=DIR overrides the plugin dir
#   -D<opt>=<val> meson option, e.g. -Ddxrt=enabled -Dvnpu=disabled -Drga=auto (meson_options.txt)
#   --install     install to /opt/deepx/stream (or --prefix) + the plugin dir (sudo), then check it loads
#   --uninstall   remove what --install installed (needs the same build directory)
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
DEFAULT_PREFIX=/opt/deepx/stream PREFIX=
LDCONF=/etc/ld.so.conf.d/dxstream.conf
MESON_D='' TYPE=release DIR=build CLEAN=0 TEST=0 BUILD_TESTS=0 INSTALL=0 UNINSTALL=0
die() { echo "build.sh: $*" >&2; exit 1; }
warn() { echo "build.sh: warning: $*" >&2; }

while [ $# -gt 0 ]; do
  case $1 in
    --debug) TYPE=debug DIR=build-debug ;;
    --clean) CLEAN=1 ;;
    --test) TEST=1 ;;
    --build-tests) BUILD_TESTS=1 ;;
    --prefix) [ $# -ge 2 ] || die "--prefix needs a directory"; PREFIX=$2; shift ;;
    --prefix=*) PREFIX=${1#--prefix=} ;;
    -D) [ $# -ge 2 ] || die "-D needs <option>=<value>"; MESON_D="$MESON_D-D$2
"; shift ;;
    -D*=*) MESON_D="$MESON_D$1
" ;;
    --install) INSTALL=1 ;;
    --uninstall) UNINSTALL=1 ;;
    -h|--help) sed -n '2,13p' "$0" | cut -c3-; exit 0 ;;
    *) die "unknown option $1 (see --help)" ;;
  esac
  shift
done
# the last -Dprefix wins over --prefix, so plugindir and the hints below follow it
p=$(printf '%s' "$MESON_D" | sed -n 's/^-Dprefix=//p' | tail -n 1)
if [ -n "$p" ]; then PREFIX=$p MESON_D=$(printf '%s' "$MESON_D" | sed '/^-Dprefix=/d'); fi
case $PREFIX in ''|/*) ;; *) PREFIX="$(pwd)/$PREFIX" ;; esac
[ $INSTALL = 1 ] && [ $UNINSTALL = 1 ] && die "--install and --uninstall together"

B="$ROOT/$DIR"
SUDO=
[ "$(id -u)" = 0 ] || SUDO=sudo
# sudo leaves root-owned files (install log, .ninja_log) that break later user builds
fix_owner() { if [ -n "$SUDO" ]; then $SUDO chown -R "$(id -u):$(id -g)" "$B"; fi; }
# prefix/plugindir the build directory was configured with
opt() {
  python3 -c 'import json,sys; print(next(o["value"] for o in json.load(open(sys.argv[1])) if o["name"] == sys.argv[2]))' \
    "$B/meson-info/intro-buildoptions.json" "$1"
}
# a custom prefix gets no ld.so.conf entry and needs sudo only when not writable
use_prefix() {
  PREFIX=$(opt prefix) PLUGINDIR=$(opt plugindir)
  if [ "$PREFIX" != $DEFAULT_PREFIX ] && mkdir -p "$PREFIX" "$PLUGINDIR" 2>/dev/null && [ -w "$PREFIX" ] && [ -w "$PLUGINDIR" ]; then SUDO=; fi
}

if [ $UNINSTALL = 1 ]; then
  [ -f "$B/meson-logs/install-log.txt" ] || die "no install log in $B; remove $DEFAULT_PREFIX and libgstdxstream*.so in the GStreamer plugin dir by hand"
  use_prefix
  $SUDO ninja -C "$B" uninstall >/dev/null
  if [ "$PREFIX" = $DEFAULT_PREFIX ]; then
    $SUDO rm -f "$LDCONF"
    $SUDO ldconfig
    if [ -d "$PREFIX" ]; then $SUDO find "$PREFIX" -depth -type d -empty -delete; fi
  fi
  fix_owner
  echo "uninstalled"
  exit 0
fi

command -v meson >/dev/null || die "meson not found; run scripts/install_build_deps.sh"
[ "$(printf '1.0\n%s\n' "$(meson --version)" | sort -V | head -1)" = 1.0 ] || die "meson $(meson --version) < 1.0; run scripts/install_build_deps.sh"
PLUGINDIR=$(pkg-config --variable=pluginsdir gstreamer-1.0 2>/dev/null) || die "GStreamer dev files not found; run scripts/install_build_deps.sh"

if [ $CLEAN = 1 ]; then rm -rf "$B"; fi
if [ ! -f "$B/build.ninja" ]; then
  # Ubuntu 20.04 arm64: gcc 9 is too old for subprojects/dxpp
  if [ "$(uname -m)" = aarch64 ] && [ "$(gcc -dumpversion | cut -d. -f1)" -lt 10 ] && command -v gcc-10 >/dev/null; then
    export CC=gcc-10 CXX=g++-10
  fi
fi
set --
if [ $TEST = 1 ] || [ $BUILD_TESTS = 1 ]; then set -- -Dtests=true; fi
if [ -n "$PREFIX" ]; then set -- "$@" -Dprefix="$PREFIX" -Dplugindir="$PREFIX/lib/gstreamer-1.0"; fi
# -D options go last so they win over the ones above; one per line
IFS='
'
# shellcheck disable=SC2086
set -- "$@" $MESON_D
unset IFS
if [ ! -f "$B/build.ninja" ]; then
  meson setup "$B" "$ROOT" -Dbuildtype=$TYPE -Dprefix=$DEFAULT_PREFIX -Dlibdir=lib \
    -Dplugindir="$PLUGINDIR" -Dtests=false "$@"
elif [ $# -gt 0 ]; then
  meson configure "$B" "$@"
fi
meson compile -C "$B"

if [ $TEST = 1 ]; then meson test -C "$B" --print-errorlogs; fi

if [ $INSTALL = 1 ]; then
  use_prefix
  if [ "$PREFIX" = $DEFAULT_PREFIX ] && dpkg-query -W -f='${Status}' dxstream 2>/dev/null | grep -q 'ok installed'; then
    die "the dxstream deb is installed; remove it first (sudo apt remove dxstream)"
  fi
  $SUDO "$(command -v meson)" install -C "$B" --no-rebuild --quiet
  if [ "$PREFIX" = $DEFAULT_PREFIX ]; then
    echo "$PREFIX/lib" | $SUDO tee "$LDCONF" >/dev/null
    $SUDO ldconfig
  else
    export GST_PLUGIN_PATH="$PLUGINDIR${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
    export LD_LIBRARY_PATH="$PREFIX/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  fi
  fix_owner
  if command -v gst-inspect-1.0 >/dev/null; then
    got=$(gst-inspect-1.0 dxstream 2>/dev/null | sed -n 's/^ *Filename *//p')
    [ "$got" = "$PLUGINDIR/libgstdxstream.so" ] ||
      die "GStreamer did not load $PLUGINDIR/libgstdxstream.so (got: ${got:-nothing}); an older DX-Stream on GST_PLUGIN_PATH?"
    if [ -e "$PREFIX/lib/modules/dxs-vnpu.so" ] && ! gst-inspect-1.0 dxvnpudec >/dev/null 2>&1; then
      warn "dxvnpudec/dxvnpuenc not registered (needs libdxvnpu at run time)"
    fi
  else
    warn "gst-inspect-1.0 not found; skipped the load check"
  fi
  echo "installed to $PREFIX and $PLUGINDIR"
  if [ "$PREFIX" != $DEFAULT_PREFIX ]; then
    echo "to use it: export GST_PLUGIN_PATH=$PLUGINDIR LD_LIBRARY_PATH=$PREFIX/lib"
  fi
fi
