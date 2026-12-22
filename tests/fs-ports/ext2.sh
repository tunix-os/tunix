#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
partition=tunix:disk1p1

# Corrupt a single summary counter in a regular image. e2fsck must report its
# documented status separately for a diagnosis, a repair, and a clean recheck.
mkdir -p /tmp/ext2-tests /mnt/volume
cd /tmp/ext2-tests
truncate -s 64M image
mke2fs -q -F -t ext2 -b 4096 image
printf '\000\000' | dd of=image bs=1 seek=4108 conv=notrunc status=none
rc=0; fsck -fn image || rc=$?
test "$rc" -eq 4
rc=0; fsck -t ext2 -fy image || rc=$?
test "$rc" -eq 1
e2fsck -fn image

printf 'label: gpt\n,300M,L\n' | sfdisk --wipe never --wipe-partitions never tunix:disk1
if mke2fs -q -F -t ext2 tunix:disk0p1 || mke2fs -q -F -t ext2 tunix:disk1; then exit 1; fi
if mke2fs -q -F -t ext4 -O inline_data "$partition" || mke2fs -q -F -t ext3 "$partition"; then exit 1; fi
uuid=9ab6cf97-de52-4bf1-8a6b-1200ee066002
mkfs.ext2 -q -F -U "$uuid" -L TESTROOT "$partition"
partition=tunix:$uuid
dumpe2fs -h "$partition" >header
for feature in sparse_super large_file filetype resize_inode dir_index ext_attr; do
    grep '^Filesystem features:' header | grep -w "$feature" >/dev/null
done
e2label "$partition" TUNIXROOT
test "$(e2label "$partition")" = TUNIXROOT
if tune2fs -O metadata_csum "$partition"; then exit 1; fi
mount -t ext2 disk1p1 /mnt/volume
if tune2fs -L LIVE "$partition"; then exit 1; fi
echo "guest ext2 $1" >/mnt/volume/proof.txt
setfacl --set u::rw-,u:2000:r--,g::r--,m::r--,o::--- /mnt/volume/proof.txt
mkdir /mnt/volume/index
i=0
while [ "$i" -lt 350 ]; do : >"/mnt/volume/index/record-with-a-long-name-$i"; i=$((i + 1)); done
umount /mnt/volume
rc=0; e2fsck -fyD "$partition" || rc=$?
test "$rc" -le 1
fsck.ext2 -fn "$partition"
mount -t ext2 disk1p1 /mnt/volume
test "$(cat /mnt/volume/proof.txt)" = "guest ext2 $1"
test -f /mnt/volume/index/record-with-a-long-name-349
getfacl -n /mnt/volume/proof.txt | grep '2000:r--'
umount /mnt/volume
echo 'Native ext2 utilities passed'
