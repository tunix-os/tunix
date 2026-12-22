#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
for old in tvvt tunix-compositor tunix-desktop; do
    [ -x "/usr/bin/$old" ] && [ ! -L "/usr/bin/$old" ] || exit 1
done
[ ! -e /usr/bin/tvvt-wc ]
mkdir -p "$HOME/.config/tunix-desktop"
settings="$HOME/.config/tunix-desktop/appearance.conf"
printf 'frame_style=trace\n' > "$settings"
tpkg add --replace /home/tunix-compositor.tpkg /home/libwlroots-0.20.tpkg /home/tunix-desktop.tpkg
[ "$(cat "$settings")" = frame_style=trace ]
[ "$(readlink /usr/bin/tvvt)" = tvvtt ]
[ "$(readlink /usr/bin/tunix-desktop)" = tvvt-wc ]
[ "$(readlink /usr/bin/tunix-compositor)" = twc ]
tunix-desktop --defaults >/dev/null
for program in tvvtt twc tvvt-wc tvvt tunix-desktop tunix-compositor; do
    tpkg owner "/usr/bin/$program"
done
echo 'TVVT native package upgrade passed'
