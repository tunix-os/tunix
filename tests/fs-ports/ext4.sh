#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# All media is disposable. The host independently checks the final partition.
set -eu
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
mkdir -p /tmp/ext4-tests /mnt/volume
cd /tmp/ext4-tests
uuid=9ab6cf97-de52-4bf1-8a6b-1200ee066004
guid=5eb8038c-16b7-4ed7-8a3e-fdc68bc2ac06
partition=tunix:$uuid
if [ "${2:-}" = prepare ]; then
    printf 'label: gpt\nsize=300M,type=L,uuid=%s\n' "$guid" | sfdisk --wipe never --wipe-partitions never tunix:disk1
    fsck -AN | grep '/usr/sbin/e2fsck tunix:'
    fsck -N / | grep '/usr/sbin/e2fsck tunix:'
    if mkfs -t ../ext4 -F tunix:disk1p1; then exit 1; fi
    mkfs -t ext4 -q -F -U "$uuid" -L TESTROOT tunix:disk1p1
    dumpe2fs -h "$partition" >header
    for feature in extent 64bit metadata_csum metadata_csum_seed flex_bg has_journal fast_commit orphan_file; do
        grep '^Filesystem features:' header | grep -w "$feature" >/dev/null
    done
    tune2fs -L TUNIXROOT -o journal_data -E mount_opts=commit=7 "$partition"
    mount -t ext4 "$partition" /mnt/volume
    mount | grep 'on /mnt/volume type ext4 .*data=journal,nofast_commit,commit=7'
    umount /mnt/volume
    dumpe2fs -h "$partition" >header
    grep -E '^Mount count: +1$' header
    if grep -E '^Last mount time: +n/a' header; then exit 1; fi
    # Explicit data=ordered below overrides the persisted full-journal default.
    test "$(e2label "$partition")" = TUNIXROOT
    e2freefrag "$partition"
    if mount -t ext2 "$partition" /mnt/volume; then exit 1; fi
    if mount -t ext4 -o data=journal,fast_commit "$partition" /mnt/volume; then exit 1; fi
    mode=ordered,fast_commit
    if [ "$1" = 4096 ]; then mode=journal,nofast_commit; fi
    mount -t ext4 -o data="$mode",commit=1 "$partition" /mnt/volume
    mount | grep "on /mnt/volume type ext4 .*data=$mode,commit=1"
    if tune2fs -L LIVE "$partition" || fsck.ext4 -p "$partition"; then exit 1; fi
    if debugfs -w -R 'write /dev/null /leak' "$partition"; then exit 1; fi
    test ! -e /mnt/volume/leak
    echo "synced on $1" >/mnt/volume/durable
    filefrag -v -s /mnt/volume/durable >map
    grep 'Filesystem type is: ext4' map
    grep '1 extent found' map
    grep 'last' map
    sync -f /mnt/volume/durable
    # Establish a checkpointable base. A second fsync on the existing
    # inode may use the compact range log only when file data is ordered.
    fast=$(sysctl -n fs.ext4.fast_commits)
    full=$(sysctl -n fs.ext4.full_commits)
    journal=$(sysctl -n fs.ext4.log_bytes)
    echo "followup" >>/mnt/volume/durable
    sync -d /mnt/volume/durable
    if [ "$1" = 4096 ]; then
        test "$(sysctl -n fs.ext4.full_commits)" -gt "$full"
    else
        test "$(sysctl -n fs.ext4.fast_commits)" -gt "$fast"
    fi
    test "$(sysctl -n fs.ext4.log_bytes)" -gt "$journal"
    test "$(sysctl -n fs.ext4.aborts)" -eq 0
    echo "global $1" >/mnt/volume/namespace
    sync
    mkdir /mnt/volume/dirsync
    chattr +DSj /mnt/volume/dirsync
    printf 'durable child' >/mnt/volume/dirsync/sync
    lsattr /mnt/volume/dirsync/sync | grep 'S.*e.*dirsync/sync'
    lsattr /mnt/volume/dirsync/sync | grep 'j.*dirsync/sync'
    echo "retained policy" >/mnt/volume/dirsync/logged
    chattr -j /mnt/volume/dirsync/sync
    mv /mnt/volume/dirsync/sync /mnt/volume/synchronous
    extent-stress periodic /mnt/volume/periodic
    echo 'Ready for unclean shutdown'
    exit 0
fi

selector=LABEL=TUNIXROOT
if [ "$1" = 4096 ]; then selector=PARTUUID=$guid; fi
test "$(e2label tunix:"$selector")" = TUNIXROOT
if mount -t ext4 -o ro "$selector" /mnt/volume; then exit 1; fi
if (unset TUNIX_STORAGE_FD; mount -t ext4 "$selector" /mnt/volume); then exit 1; fi
if mount -t ext4 -o ro "$selector" /mnt/volume; then exit 1; fi
mount -t ext4 "$selector" /mnt/volume
test "$(cat /mnt/volume/durable)" = "$(printf 'synced on %s\nfollowup' "$1")"
test "$(cat /mnt/volume/namespace)" = "global $1"
test "$(cat /mnt/volume/synchronous)" = "durable child"
lsattr -d /mnt/volume/dirsync | grep 'D.*j.*dirsync'
lsattr /mnt/volume/dirsync/logged | grep 'j.*dirsync/logged'
test "$(cat /mnt/volume/dirsync/logged)" = "retained policy"
echo "new child" >/mnt/volume/dirsync/after
lsattr /mnt/volume/dirsync/after | grep 'j.*dirsync/after'
test "$(wc -c </mnt/volume/periodic)" -eq 65536
test "$(tr -d P </mnt/volume/periodic | wc -c)" -eq 0
echo 'Manual journal recovery and timed commit passed'

truncate -s 64M image
mkfs -q -F image
dumpe2fs -h image | grep '^Filesystem features:' | grep -w extent
fsck -fn image
fsck -t ext4 -fn image
if fsck -t bogus image; then exit 1; fi
truncate -s 64M scratch
if fsck -n scratch; then exit 1; fi
mkfs.ext4 -q -F scratch
fsck -n scratch
truncate -s 96M image
fsck.ext4 -fn image
resize2fs image
dumpe2fs -h image >header
grep -E '^Block count: +24576$' header
fsck.ext4 -fn image

# Both normal images and broker-issued descriptors work with the offline tools.
echo 'image value' >seed
debugfs -w -R 'write seed /debug-data' image
test "$(debugfs -R 'cat /debug-data' image)" = 'image value'
e2image -r image backup
debugfs -R 'stat /debug-data' backup | grep 'Size: 12'
e2label image BEFORE
tune2fs -z undo -L AFTER image
test "$(e2label image)" = AFTER
e2undo undo image
test "$(e2label image)" = BEFORE
fsck.ext4 -fn image
echo "guest ext4 $1" >/mnt/volume/proof.txt
setfacl --set u::rw-,u:2000:r--,g::r--,m::r--,o::--- /mnt/volume/proof.txt
chattr +i /mnt/volume/proof.txt
lsattr -d /mnt/volume/proof.txt | grep 'i.*e.*proof.txt'
if printf damaged >>/mnt/volume/proof.txt; then exit 1; fi
if rm /mnt/volume/proof.txt; then exit 1; fi
chattr -i /mnt/volume/proof.txt
chattr +Ad /mnt/volume/proof.txt
if chattr +c /mnt/volume/proof.txt; then exit 1; fi
mkdir /mnt/volume/index
chattr +T /mnt/volume/index
lsattr -d /mnt/volume/index | grep 'T.*index'
chattr -T /mnt/volume/index
i=0
while [ "$i" -lt 350 ]; do : >"/mnt/volume/index/record-with-a-long-name-$i"; i=$((i + 1)); done
umount /mnt/volume
rc=0; e2fsck -fyD "$partition" || rc=$?
test "$rc" -le 1
fsck.ext4 -fn "$partition"
fsck -fn "$partition"
test "$(debugfs -R 'cat /proof.txt' "$partition")" = "guest ext4 $1"
debugfs -R 'stat /proof.txt' "$partition" | grep 'Flags: 0x800c0'
e2image -r "$partition" snapshot
debugfs -R 'stat /proof.txt' snapshot | grep 'Flags: 0x800c0'
echo 'Native ext4 image, undo and debug tools passed'
index=0
for mode in journal writeback ordered; do
    index=$((index + 1))
    mount -t ext4 -o data="$mode",nofast_commit "$partition" /mnt/volume
    mount | grep "on /mnt/volume type ext4 .*data=$mode,nofast_commit"
    test "$(cat /mnt/volume/proof.txt)" = "guest ext4 $1"
    test -f /mnt/volume/index/record-with-a-long-name-349
    lsattr -dv /mnt/volume/proof.txt | grep 'd.*A.*e.*proof.txt'
    getfacl -n /mnt/volume/proof.txt | grep '2000:r--'
    dd if=/dev/zero of=/mnt/volume/"$mode" bs=64K count=64 conv=fsync status=none
    echo "$mode" >>/mnt/volume/"$mode"
    mv /mnt/volume/"$mode" /mnt/volume/index/"$mode"
    extent-stress pressure /mnt/volume/fill
    extent-stress "/mnt/volume/stress-$mode" "$(($1 + index))" 2048
    namespace-stress /mnt/volume save
    umount /mnt/volume
    fsck.ext4 -fn "$partition"
    mount -t ext4 -o data="$mode" "$partition" /mnt/volume
    namespace-stress /mnt/volume check
    umount /mnt/volume
    fsck.ext4 -fn "$partition"
done
mount -t ext4 -o ro "$partition" /mnt/volume
for mode in journal writeback ordered; do
    test "$(tail -c +"$((4194304 + 1))" /mnt/volume/index/"$mode")" = "$mode"
done
umount /mnt/volume
echo 'Native ext4 utilities passed'
