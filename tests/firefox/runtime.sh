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
TUNIX_FIREFOX_TRACE=1 "$app/js" --fast-warmup --no-threads "$tests/bailout.js"
"$app/js" --fast-warmup --no-threads "$tests/jit.js" ion
"$app/js" --no-ion --baseline-eager "$tests/jit.js" baseline
"$app/js" --portable-baseline "$tests/jit.js" portable
"$app/js" --fast-warmup "$tests/debugger.js"
"$app/js" --fast-warmup "$tests/concurrent.js"
"$app/js" --portable-baseline "$tests/wasm.js"
firefox-checkpoint --no-jit "$app/js" "$tests/engine.js"
firefox-checkpoint --no-jit "$app/js" --ion-eager --no-portable-baseline "$tests/jit.js" denied
echo "Firefox native qualification passed"
