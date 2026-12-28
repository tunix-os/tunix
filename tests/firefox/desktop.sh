#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
# Use the same launcher, backend selection and environment as the session.
# Trace is test-only and is never set by the package.
export TUNIX_FIREFOX_TRACE=1
app=/usr/lib/firefox-esr
fixtures=/usr/share/firefox-test
mkdir "$HOME/firefox-fixture"
mkdir -p "$HOME/Downloads" "$HOME/Documents" "$HOME/.config"
# Exercise a normal login's XDG layout even in the minimal test image.
cat > "$HOME/.config/user-dirs.dirs" <<'EOF'
XDG_DOWNLOAD_DIR="$HOME/Downloads"
XDG_DOCUMENTS_DIR="$HOME/Documents"
EOF
cd "$HOME/firefox-fixture"
mkdir profile
"$app/certutil" -N -d "sql:$PWD/profile" --empty-password
"$app/certutil" -A -n 'Tunix fixture' -t C,, -d "sql:$PWD/profile" -i "$fixtures/issuer.crt"
cp "$fixtures/filter.html" proof.html
# Host fixture supplies a renderer token for this disposable profile only.
case "${1:-}" in *[!a-zA-Z0-9_-]*) exit 2;; esac
printf 'window.allowed = true; window.expectedRenderer = "%s";\n' "${1:-}" >allowed.js
echo 'window.advert = true;' >adserver.js
firefox-peer &
server=$!
trap 'kill "$server" 2>/dev/null || :' EXIT
firefox -no-remote -profile "$PWD/profile" file:///usr/share/firefox-test.html
test -s profile/extensions/uBlock0@raymondhill.net.xpi
result="$HOME/Downloads/tunix-fixture.txt"
read -r heading <"$result"
test "$heading" = "Tunix browser download"
cat "$result"
echo 'Firefox XDG download passed'
