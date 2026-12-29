#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
umask 077
runtime=$(mktemp -d /tmp/test-xwayland.XXXXXXXX)
trap 'rm -rf -- "$runtime"' EXIT
export XDG_RUNTIME_DIR="$runtime" HOME="$runtime" WAYLAND_DISPLAY=parent
unset WAYLAND_SOCKET DISPLAY XAUTHORITY
cd "$runtime"
if ! /usr/bin/xwayland-smoke; then
    echo 'Xwayland fixture failed'
    exit 1
fi
echo 'Xwayland native qualification passed'
