#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Requires an active TVVT seat. Keep each scene in its own process and
# separate CPU round trips from unpaced rendering throughput.
set -eu
x11-roundtrip
x11perf -repeat 1 -reps 512 -putimage100 -shmput100
for api in glmark2 glmark2-egl glmark2-es2 glmark2-es2-wayland; do
    echo "Begin $api"
    "$api" --size 640x480 --reuse-context -b build:duration=2 -b texture:duration=2
    echo "End $api"
done
