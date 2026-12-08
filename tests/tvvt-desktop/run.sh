#!/bin/sh
set -eu
umask 077
runtime=$(mktemp -d /tmp/test-tvvt-desktop.XXXXXXXX)
trap 'rm -rf -- "$runtime"' EXIT
export XDG_RUNTIME_DIR="$runtime" WAYLAND_DISPLAY=parent
export SHELL=/usr/bin/tvvt-desktop-probe TVVT_TEST_DIR="$runtime"
export HOME="$runtime"
unset XCURSOR_THEME XCURSOR_SIZE
mkdir -p "$HOME/.config/tunix-desktop"
printf 'frame_style=classic\n' > "$HOME/.config/tunix-desktop/appearance.conf"
cat > "$HOME/.config/tunix-desktop/theme" <<'EOF'
active=#445566
inactive=#334455
buttons=x+-
EOF
/usr/bin/tvvt-desktop-probe --run
