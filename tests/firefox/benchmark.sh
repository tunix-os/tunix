#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export PATH=/usr/bin:/bin LANG=C.UTF-8 HOME="$PWD"
app=/usr/lib/firefox-esr-tests
tests=/usr/share/firefox-test
echo "JS: interpreter"
"$app/js" --no-portable-baseline --no-blinterp --no-baseline --no-ion "$tests/compute.js"
echo "JS: portable baseline"
"$app/js" --portable-baseline "$tests/compute.js"
echo "JS: native interpreter"
"$app/js" --no-baseline --no-ion "$tests/compute.js"
echo "JS: baseline compiler"
"$app/js" --no-ion "$tests/compute.js"
echo "JS: default"
"$app/js" "$tests/compute.js"
if [ -d "$tests/octane" ]; then
    (
        cd "$tests/octane"
        while read -r name; do
            "$app/js" run.js "$name" default
            "$app/js" --portable-baseline run.js "$name" portable
        done < cases
    )
fi
exec sh "$tests/headless.sh" --benchmark
