#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
cd /tmp
for driver in gnu-ed sdk-ed; do
    printf 'a\nTunix editor input\n.\ns/editor/compiler/\nw %s.out\nq\n' "$driver" |
        "/usr/bin/$driver" -s
    test "$(cat "$driver.out")" = 'Tunix compiler input'
done
echo 'GNU and SDK ed passed'
