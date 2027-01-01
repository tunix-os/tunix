#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export HOME="$PWD" PATH=/usr/bin:/bin LANG=C.UTF-8 MOZ_HEADLESS=1 TMPDIR="$PWD"
export XDG_RUNTIME_DIR="$PWD" TUNIX_FIREFOX_TRACE=1
mkdir profile
certutil=/usr/lib/firefox-esr/certutil
"$certutil" -N -d "sql:$PWD/profile" --empty-password
"$certutil" -A -n 'Tunix network' -t C,, -d "sql:$PWD/profile" -i /etc/ssl/certs/ca-certificates.crt
firefox-datagrams "$FIREFOX_UDP_PORT"
firefox -no-remote -profile "$PWD/profile" --headless --screenshot "$PWD/site.png" \
    --window-size 800,600 "$FIREFOX_URL"
firefox-pixels site.png
if [ -n "${FIREFOX_HTTP2:-}" ]; then
    h2() {
        firefox -no-remote -profile "$PWD/profile" --headless --screenshot "$PWD/$1.png" \
            --window-size 800,600 "https://$1.$FIREFOX_HTTP2/"
        firefox-pixels "$1.png"
    }
    h2 native
    # Then exercise Firefox's opt-in, independent TRR path. Bootstrap at
    # the local peer and allow its private QEMU address in this test only.
    cat > profile/user.js <<EOF
user_pref("network.trr.mode", 3);
user_pref("network.trr.uri", "https://resolver.$FIREFOX_HTTP2/trr");
user_pref("network.trr.bootstrapAddr", "10.0.2.2");
user_pref("network.trr.confirmationNS", "skip");
user_pref("network.trr.allow-rfc1918", true);
user_pref("network.trr.useGET", false);
EOF
    h2 trr
fi
echo 'Firefox native qualification passed'
