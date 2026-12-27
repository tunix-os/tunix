#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export HOME="$PWD" PATH=/usr/bin:/bin LANG=C.UTF-8 MOZ_HEADLESS=1 TMPDIR="$PWD"
export XDG_RUNTIME_DIR="$PWD" TUNIX_FIREFOX_TRACE=1
app=/usr/lib/firefox-esr/firefox
firefox-checkpoint
"$app" --version
mkdir profile
cat > test.html <<'HTML'
<!doctype html>
<meta charset="utf-8">
<style>body { margin:0; background:#254277; color:white; }</style>
<canvas width="120" height="120"></canvas>
<h1>Firefox on Tunix</h1>
<script>
// Exercise executable memory from the actual document worker, not only
// the standalone shell. The module exports a function returning 42.
const wasm = Uint8Array.of(
  0,97,115,109,1,0,0,0, 1,5,1,96,0,1,127, 3,2,1,0,
  7,5,1,1,102,0,0, 10,6,1,4,0,65,42,11);
const module = new WebAssembly.Module(wasm);
if (new WebAssembly.Instance(module).exports.f() !== 42) throw new Error("Wasm");
// Reach the normal off-thread thresholds in a real content process.
// Require the computed value before painting the fixture's success pixel.
function checksum(input) {
  let value = 0;
  for (let i = 0; i < input.length; ++i) value += input[i].n;
  return value;
}
const rows = Array.from({length: 64}, (_, n) => ({n}));
let total = 0;
for (let i = 0; i < 12000; ++i) total += checksum(rows);
if (total !== 24192000) throw new Error("JS checksum");
const ctx = document.querySelector("canvas").getContext("2d");
ctx.fillStyle = "#60c280";
ctx.fillRect(0, 0, 120, 120);
</script>
HTML
mode=${1:-}
if [ "$mode" = --benchmark ]; then
    set -- fresh warm1 warm2 warm3 warm4 warm5
else
    set -- fresh warm repeat
fi
for pass do
    echo "Firefox profile=$pass"
    # Scrolling a firmware framebuffer can dominate a short browser run.
    # Collect the worker diagnostics and timing in order, then print them
    # after waitpid. Keep the log available on a failed launch too.
    status=0
    firefox-checkpoint "$app" -no-remote -profile "$PWD/profile" --headless \
        --screenshot "$PWD/$pass.png" --window-size 800,600 "file://$PWD/test.html" \
        >"$pass.log" 2>&1 || status=$?
    cat "$pass.log"
    test "$status" -eq 0 || exit "$status"
    firefox-pixels "$pass.png"
done
# Repeat with irreversible opt-out across exec and child creation. JavaScript
# must still run, and the engine must not claim native Wasm is available.
cat > portable.html <<'HTML'
<!doctype html>
<meta charset="utf-8">
<style>body { margin:0; background:#254277; }</style>
<canvas width="120" height="120"></canvas>
<script>
if (typeof WebAssembly !== "undefined") throw Error("Wasm with no JIT");
function plusOne(x) { return x + 1; }
let sum = 0;
for (let i = 0; i < 1000; ++i) sum += plusOne(i);
if (sum !== 500500) throw Error("Portable JS");
// Expat runs inside Firefox's ahead-of-time RLBox module. A process
// which cannot publish new code still needs that parser and its callbacks.
const parser = new DOMParser();
const xml = parser.parseFromString('<r xmlns="urn:tunix">x&amp;β</r>', "application/xml");
if (xml.documentElement.namespaceURI !== "urn:tunix" ||
    xml.documentElement.textContent !== "x&β") throw Error("XML callback");
const invalid = parser.parseFromString("<x></y>", "application/xml");
if (invalid.documentElement.localName !== "parsererror") throw Error("invalid XML accepted");
const ctx = document.querySelector("canvas").getContext("2d");
ctx.fillStyle = "#60c280";
ctx.fillRect(0, 0, 120, 120);
</script>
HTML
firefox-checkpoint --no-jit "$app" -no-remote -profile "$PWD/profile" --headless \
    --screenshot "$PWD/portable.png" --window-size 800,600 "file://$PWD/portable.html"
firefox-pixels portable.png
if [ "$mode" != --benchmark ]; then
    # The diagnostic runs above choose their profile and disable remoting.
    # Also cover the installed command's ordinary first run and the XDG
    # profile that an application launched from the desktop would reuse.
    unset TUNIX_FIREFOX_TRACE
    export XDG_CONFIG_HOME="$HOME/.config" XDG_CACHE_HOME="$HOME/.cache"
    firefox --headless --screenshot "$PWD/default.png" --window-size 800,600 "file://$PWD/test.html"
    firefox-pixels default.png
    profiles="$XDG_CONFIG_HOME/mozilla/firefox"
    test -s "$profiles/profiles.ini"
    test -s "$profiles"/*/extensions/uBlock0@raymondhill.net.xpi
    echo 'Firefox default profile passed'
fi
echo 'Firefox native qualification passed'
