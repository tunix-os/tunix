#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
bin=$(realpath "$1")
backing=
pid=
mount=$(mktemp -d "$bin/mount.XXXXXXXX")
cleanup() {
    fusermount3 -uz "$mount" 2>/dev/null || :
    if [ -n "${pid-}" ]; then
        kill "$pid" 2>/dev/null || :
        wait "$pid" || :
    fi
    rmdir "$mount"
    if [ -n "${backing-}" ]; then
        rm -f "$backing/ready" "$backing/stream"
        rmdir "$backing"
    fi
}
trap cleanup EXIT
"$bin/userfs-async" "$mount"
case "${2-}" in
    through|writeback)
        backing=$(mktemp -d "$bin/backing.XXXXXXXX")
        touch "$backing/ready"
        if [ "$2" = writeback ]; then export UF_WB=1; fi
        (cd "$backing" && exec "$bin/userfs-mirror" -f "$mount") &
        ready=ready
        ;;
    *)
        "$bin/userfs-reference" -f "$mount" &
        ready=bytes
        ;;
esac
pid=$!
for i in $(seq 1 100); do
    if [ -f "$mount/$ready" ]; then break; fi
    kill -0 "$pid"
    sleep .05
done
if [ -n "${backing-}" ]; then
    "$bin/userfs-bench" "$mount" "$2" "$backing"
else
    "$bin/userfs-bench" "$mount" "${2:-1}"
fi
fusermount3 -uz "$mount"
wait "$pid"
trap - EXIT
rmdir "$mount"
if [ -n "$backing" ]; then
    rm "$backing/ready"
    rmdir "$backing"
fi
