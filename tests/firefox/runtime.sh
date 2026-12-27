#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export PATH=/usr/bin:/bin LANG=C.UTF-8 HOME="$PWD"
app=/usr/lib/firefox-esr-tests
tests=/usr/share/firefox-test
/usr/lib/firefox-esr/firefox-runtime
"$app/js" "$tests/engine.js"
"$app/js" "$tests/wasm.js"
firefox-checkpoint --no-jit "$app/js" "$tests/engine.js"
firefox-checkpoint --no-jit "$app/js" -e 'assertEq(typeof WebAssembly, "undefined")'
echo "Firefox native qualification passed"
