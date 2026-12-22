#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# The runner attaches a fresh scratch namespace after the mounted boot root.
set -eu
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
sector=$1
mkdir -p /tmp/fat-tests
cd /tmp/fat-tests
mkfs.fat -C -F 32 -n TUFAT image 65536
fsck.vfat -n image
fsck -n image
test "$(fatlabel image)" = TUFAT

# Run the pinned upstream byte-for-byte checks, including repair and recheck.
# Upstream designates check-huge as an expected failure.
tar xf /usr/share/dosfstools-tests.tar
mkdir -p src
for tool in mkfs.fat fsck.fat fatlabel; do ln -s /usr/sbin/$tool src/$tool; done
cd tests
export XXD_FOUND=yes srcdir=.
command -v xxd >/dev/null
pass=0
xfail=0
for casefile in ./*.mkfs ./*.fsck ./*.label; do
    if sh "./test-${casefile##*.}" "$casefile"; then
        pass=$((pass + 1))
    else
        status=$?
        if [ "$casefile" != ./check-huge.fsck ] || [ "$status" != 1 ]; then
            echo "Upstream failure in $casefile (status $status)" >&2
            /bin/sysctl vm.physical_pages vm.free_pages vm.cache_frames vm.cache_dirty vm.cache_evictions
            exit 1
        fi
        xfail=$((xfail + 1))
    fi
done
test $((pass + xfail)) -eq 40
echo "dosfstools upstream: $pass passed, $xfail expected failures"
printf 'label: gpt\n,300M,U\n' | sfdisk --wipe never --wipe-partitions never tunix:disk1
if mkfs.fat -F 32 tunix:disk1 || mkfs.fat -F 32 tunix:disk0p1; then exit 1; fi
mkfs.fat -F 32 -s 1 -i 1A2B3C4D -n TUNIXESP tunix:disk1p1
fsck.fat -n tunix:1a2b-3C4D
fatlabel tunix:disk1p1 NEWESP
test "$(fatlabel tunix:disk1p1)" = NEWESP
mkdir -p /mnt/esp
mount -t fat32 disk1p1 /mnt/esp
if mkfs.fat -F 32 tunix:disk1p1; then exit 1; fi
echo "guest FAT $sector" >/mnt/esp/proof.txt
umount /mnt/esp
fsck.fat -n tunix:1a2b-3C4D
echo 'Native FAT utilities passed'
