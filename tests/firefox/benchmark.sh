#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export PATH=/usr/bin:/bin LANG=C.UTF-8 HOME="$PWD"
app=/usr/lib/firefox-esr-tests
tests=/usr/share/firefox-test
echo "JS: interpreter"
"$app/js" --no-portable-baseline "$tests/compute.js"
echo "JS: portable baseline"
"$app/js" "$tests/compute.js"
exec sh "$tests/headless.sh" --benchmark
