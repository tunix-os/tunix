#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
umask 077
# Both halves of an upgrade must be able to launch the companion programs.
for pair in tvvt:tvvtt tunix-desktop:tvvt-wc tunix-compositor:twc; do
    [ -x "/usr/bin/${pair#*:}" ]
    [ "$(readlink "/usr/bin/${pair%:*}")" = "${pair#*:}" ]
done
runtime=$(mktemp -d /tmp/test-tvvt-desktop.XXXXXXXX)
trap 'rm -rf -- "$runtime"' EXIT
export XDG_RUNTIME_DIR="$runtime" WAYLAND_DISPLAY=parent
export SHELL=/usr/bin/tvvt-desktop-probe TVVT_TEST_DIR="$runtime"
export HOME="$runtime"
unset XCURSOR_THEME XCURSOR_SIZE
mkdir -p "$HOME/.config/tunix-desktop" "$HOME/.config/tvvt-wc"
config="$HOME/.config/tvvt-wc/shortcuts.conf"
tvvt-wc --help > /dev/null
tvvt-wc --defaults > "$config"
tvvt-wc --check-config "$config"
printf 'Super+Return = off\nSuper+Enter = launcher\n' > "$config"
if tvvt-wc --check-config "$config" 2>/dev/null; then exit 1; fi
printf 'Ctrl+Alt+BackSpace = off\n' > "$config"
if tvvt-wc --check-config "$config" 2>/dev/null; then exit 1; fi
printf 'F1 = workspace 18446744073709551616\n' > "$config"
if tvvt-wc --check-config "$config" 2>/dev/null; then exit 1; fi
printf 'F1 = lock-style light\nF7 = notify sample\nSuper+Enter = off\nCtrl+Tab = cycle\n' > "$config"
printf 'F8 = notify %0160d\n' 0 >> "$config"
tvvt-wc --check-config "$config"
printf 'frame_style=classic\n' > "$HOME/.config/tunix-desktop/appearance.conf"
cat > "$HOME/.config/tunix-desktop/theme" <<'EOF'
active=#445566
inactive=#334455
buttons=x+-
EOF
/usr/bin/tvvt-desktop-probe --run
