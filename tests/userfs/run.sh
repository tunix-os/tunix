#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export PATH=/usr/bin:/bin:/sbin
cd /tmp
dir=$(mktemp -d /tmp/userfs.XXXXXXXX)
trap 'status=$?; if test "$status" != 0; then echo "Userfs failure $status"; fi' EXIT
ready() {
    for n in $(seq 1 100); do
        if [ -f "$1" ]; then return 0; fi
        kill -0 "$pid"
        sleep .05
    done
    return 1
}

reference() {
    userfs-reference -f -o ro "$dir" &
    pid=$!
    ready "$dir/bytes"
    userfs-bench "$dir" "$1"
    fusermount3 -u "$dir"
    wait "$pid"
}
loopback() {
    if [ "$1" = writeback ]; then
        (cd "$backing" && UF_WB=1 exec userfs-mirror -f -o writeback_cache "$dir") &
    else
        (cd "$backing" && exec userfs-mirror -f "$dir") &
    fi
    pid=$!
    ready "$dir/ready"
    if [ "$2" = bench ]; then
        userfs-bench "$dir" "$1" "$backing"
    elif [ "$1" = writeback ]; then
        userfs-mutate "$dir" "$backing"
    else
        userfs-mutate "$dir"
    fi
    fusermount3 -u "$dir"
    wait "$pid"
}
backing=$(mktemp -d /tmp/backing.XXXXXXXX)
touch "$backing/ready"
if [ "${1-}" = bench ]; then
    reference sweep
    reference pages
    reference faults
    UF_DIRECT=1 reference sweep
    loopback through bench
    loopback writeback bench
    rm "$backing/ready"
    rmdir "$backing" "$dir"
    echo 'Userfs integration passed'
    exit 0
fi

if [ "${1-}" = pressure ]; then
    # Pressure is opt-in and local to this disposable test VM. A pass over
    # the reference file exceeds this cache four times, including while mapped.
    /bin/sysctl -w vm.cache_max_pages=4096 vm.dirty_device_pages=128
    before=$(/bin/sysctl -n vm.cache_evictions)
fi

echo "Userfs checking raw endpoint"
userfs-faults
userfs-async "$dir"
# Standard daemonization forks after mount but before the first worker binds.
# Cross a deliberately small negotiated exchange boundary, then re-use the
# exact mountpoint with a fresh foreground process.
userfs-reference -o ro,max_pages=2 "$dir"
test "$(head -c 8205 "$dir/bytes" | wc -c)" -eq 8205
fusermount3 -u "$dir"
echo 'Userfs daemon mount and small exchange passed'
reference 2
if [ "${1-}" = pressure ]; then
    window=$(/bin/sysctl -n vm.readahead_pages)
    /bin/sysctl -w vm.readahead_pages=0
fi
reference pages
if [ "${1-}" = pressure ]; then
    /bin/sysctl -w vm.readahead_pages="$window"
fi
reference faults
echo 'Userfs reading tar archive'
mkdir archive
printf 'Tunix\n' >archive/file
ln -s file archive/alias
tar cf archive.tar archive
fuse-archive -f -o notrim archive.tar "$dir" &
pid=$!
ready "$dir/archive/file"
test "$(cat "$dir/archive/file")" = Tunix
test "$(cat "$dir/archive/alias")" = Tunix
if touch "$dir/new"; then exit 1; fi
fusermount3 -u "$dir"
wait "$pid"
echo 'Userfs writable loopback'
loopback through check
echo 'Userfs writeback loopback'
loopback writeback check
rm "$backing/ready"
if [ "${1-}" = pressure ]; then
    /bin/sysctl vm.cache_frames vm.cache_evictions vm.cache_refaults
    test "$(/bin/sysctl -n vm.cache_evictions)" -gt "$before"
    echo 'Userfs reclaim under pressure passed'
fi

# Deliberately leave a mounted provider and a blocked caller for the VM's
# normal TERM/KILL sequence. The marker proves LOOKUP reached the daemon.
UF_STALL=120 UF_ENTERED="$backing/entered" userfs-reference -f -o ro,auto_unmount "$dir" &
pid=$!
ready "$dir/bytes"
cat "$dir/stall" >/dev/null 2>&1 &
ready "$backing/entered"
echo 'Userfs pending request at shutdown'
echo 'Userfs integration passed'
