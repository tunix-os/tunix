#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Run identical workloads on both desktops. Keep a context across scenes.
# Switching from desktop textures to streamed vertex updates exercises
# transfer reuse that a fresh process per scene would hide.
set -eu
x11-roundtrip
wayland-roundtrip
wayland-swaps
# Separate processes, connections and contexts. The host checks overlap
# using the monotonic interval each client reports after its own warmup.
wayland-swaps &
peer=$!
wayland-swaps
wait "$peer"
x11perf -repeat 1 -reps 512 -putimage100 -shmput100
for api in glmark2 glmark2-egl glmark2-es2 glmark2-es2-wayland; do
    echo "Begin $api"
    "$api" --size 640x480 --reuse-context --frame-end swap \
        -b build:duration=2 -b texture:duration=2 -b desktop:duration=2 \
        -b buffer:duration=2 -b terrain:duration=2
    echo "End $api"
done
