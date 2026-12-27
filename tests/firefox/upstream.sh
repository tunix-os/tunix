#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export PATH=/usr/bin:/bin LANG=C.UTF-8 HOME="$PWD"
base=/usr/share/firefox-test/jit-test
count=0
failed=0
check() {
    name="$1"
    shift
    count=$((count + 1))
    if /usr/lib/firefox-esr-tests/js -f "$base/lib/prologue.js" "$@" >case.log 2>&1; then
        return
    else
        echo "FAIL $name (status $?)"
        head -n 12 case.log
        failed=$((failed + 1))
    fi
}
. "$base/cases.sh"
echo "Mozilla jit-tests: $count cases, $failed failures"
test "$count" -gt 0 && test "$failed" -eq 0 || exit 1
echo "Firefox native qualification passed"
