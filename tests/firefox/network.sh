#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export HOME="$PWD" PATH=/usr/bin:/bin LANG=C.UTF-8 MOZ_HEADLESS=1 TMPDIR="$PWD"
export XDG_RUNTIME_DIR="$PWD" TUNIX_FIREFOX_TRACE=1
mkdir profile
certutil=/usr/lib/firefox-esr/certutil
"$certutil" -N -d "sql:$PWD/profile" --empty-password
"$certutil" -A -n 'Tunix network' -t C,, -d "sql:$PWD/profile" -i /usr/share/wire-issuer.crt
firefox-datagrams "$FIREFOX_UDP_PORT"
firefox -no-remote -profile "$PWD/profile" --headless --screenshot "$PWD/site.png" \
    --window-size 800,600 "$FIREFOX_URL"
firefox-pixels site.png
if [ -n "${FIREFOX_HTTP2:-}" ]; then
    firefox -no-remote -profile "$PWD/profile" --headless --screenshot "$PWD/h2.png" \
        --window-size 800,600 "$FIREFOX_HTTP2"
    firefox-pixels h2.png
fi
echo 'Firefox native qualification passed'
