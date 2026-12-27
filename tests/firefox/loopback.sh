#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export HOME="$PWD" PATH=/usr/bin:/bin LANG=C.UTF-8 MOZ_HEADLESS=1 TMPDIR="$PWD"
export XDG_RUNTIME_DIR="$PWD" XDG_CONFIG_HOME="$PWD/.config" TUNIX_FIREFOX_TRACE=1
# Exercise the ordinary launcher, automatic profile creation and selection on
# restart. An explicit -profile would miss both parts of that integration.
firefox-loopback | {
    read -r port
    for pass in first second; do
        firefox-checkpoint /usr/bin/firefox --headless --screenshot "$PWD/$pass.png" \
            --window-size 800,600 \
            "http://127.0.0.1:$port/probe" </dev/null
        firefox-pixels "$pass.png"
    done
    read -r status
    test "$status" = complete
}
test -s .config/mozilla/firefox/profiles.ini
test -s .config/mozilla/firefox/*/extensions/uBlock0@raymondhill.net.xpi
echo 'Firefox native qualification passed'
