#!/bin/sh
set -eu
umask 077
runtime=$(mktemp -d /tmp/test-tvvt-desktop.XXXXXXXX)
trap 'rm -rf -- "$runtime"' EXIT
export XDG_RUNTIME_DIR="$runtime" WAYLAND_DISPLAY=parent
export SHELL=/usr/bin/tvvt-desktop-probe TVVT_TEST_DIR="$runtime"
unset XCURSOR_THEME XCURSOR_SIZE
/usr/bin/tvvt-desktop-probe --run
