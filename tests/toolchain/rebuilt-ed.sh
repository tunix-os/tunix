#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export PATH=/usr/bin:/bin
tpkg add /usr/share/rebuilt-ed.tpkg
test "$(tpkg owner /usr/bin/ed)" = ed
printf 'a\nalpha\nbeta\n.\n1s/alpha/edited/\nw /home/ed-result\nq\n' | /usr/bin/ed -s
test "$(cat /home/ed-result)" = "$(printf 'edited\nbeta\n')"
echo 'GNU bootstrap package installed and executed'
