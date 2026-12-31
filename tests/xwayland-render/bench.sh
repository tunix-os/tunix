#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Run identical workloads on both desktops. Keep a context across scenes.
# Switching from desktop textures to streamed vertex updates exercises
# transfer reuse that a fresh process per scene would hide.
set -eu
x11-roundtrip
wayland-roundtrip
# Independently scheduled processes, connections and contexts. Wait for
# every exit even if one fails. The collector verifies overlap and fairness
# from each client's monotonic interval, excluding setup and teardown.
swaps() {
    clients=$1
    shift
    pids=
    while [ "$clients" -gt 0 ]; do
        wayland-swaps "$@" &
        pids="$pids $!"
        clients=$((clients - 1))
    done
    result=0
    for pid in $pids; do
        wait "$pid" || result=1
    done
    [ "$result" -eq 0 ] || exit 1
}
for clients in 1 2 4 8; do swaps "$clients"; done
for clients in 1 2 4 8; do swaps "$clients" --translucent; done
x11perf -repeat 1 -reps 512 -putimage100 -shmput100
for api in glmark2 glmark2-egl glmark2-es2 glmark2-es2-wayland; do
    echo "Begin $api"
    "$api" --size 640x480 --reuse-context --frame-end swap \
        -b build:duration=2 -b texture:duration=2 -b desktop:duration=2 \
        -b buffer:duration=2 -b terrain:duration=2
    echo "End $api"
done
