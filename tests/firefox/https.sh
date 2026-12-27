#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export HOME="$PWD" PATH=/usr/bin:/bin LANG=C.UTF-8 MOZ_HEADLESS=1 TMPDIR="$PWD"
export XDG_RUNTIME_DIR="$PWD" TUNIX_FIREFOX_TRACE=1
app=/usr/lib/firefox-esr/firefox
tls=/usr/share/firefox-test
certutil=/usr/lib/firefox-esr/certutil
mkdir profile
# Control for the desktop filter test. The same two resources must both load.
echo 'user_pref("extensions.installDistroAddons", false);' >profile/user.js
cat > proof.html <<'HTML'
<!doctype html>
<meta charset="utf-8">
<body style="margin:0;background:#254277"><canvas></canvas>
<script src="/allowed.js"></script><script src="/adserver.js"></script>
<script>
  const g=document.querySelector("canvas").getContext("2d");
  if (isSecureContext && window.allowed && window.advert) {
    g.fillStyle="#60c280"; g.fillRect(0,0,100,100);
  }
</script>
HTML
echo 'window.allowed=true' > allowed.js
echo 'window.advert=true' > adserver.js
cat > denied.html <<'HTML'
<!doctype html><body style="margin:0;background:#254277"><canvas></canvas>
<script src="https://127.0.0.1:8443/allowed.js"></script>
<script>
  const g=document.querySelector("canvas").getContext("2d");
  if (!window.allowed) { g.fillStyle="#60c280"; g.fillRect(0,0,100,100); }
</script>
HTML
firefox-peer &
server=$!
trap 'kill "$server" 2>/dev/null || :' EXIT
load() {
    "$app" -no-remote -profile "$PWD/profile" --headless --screenshot "$PWD/$1.png" \
        --window-size 800,600 "$2"
}
"$certutil" -N -d "sql:$PWD/profile" --empty-password
kill -0 "$server"
load untrusted "file://$PWD/denied.html"
firefox-pixels untrusted.png
test -f rejected
# Trust the ephemeral issuer in this disposable profile only.
"$certutil" -A -n 'Tunix fixture' -t C,, -d "sql:$PWD/profile" -i "$tls/issuer.crt"
load trusted https://127.0.0.1:8443/proof.html
test ! -e profile/extensions/uBlock0@raymondhill.net.xpi
firefox-pixels trusted.png
echo 'Firefox TLS 1.3, certificate rejection, script loading and unfiltered control passed'
echo 'Firefox native qualification passed'
