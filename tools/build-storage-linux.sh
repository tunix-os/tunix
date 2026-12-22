#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Disposable comparison guest, not a host kernel installation.
set -eu
version=7.2.13
sha256=08e7b0c4f2dd1971f972da274b5e589a98989390ac56acd7a1a5af922363ea6c
work=${1:-build/storage-linux}
build_jobs=${LINUX_BUILD_JOBS:-32}
mkdir -p "$work"
archive="$work/linux-$version.tar.xz"
if [ ! -f "$archive" ]; then
    curl -fL "https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$version.tar.xz" -o "$archive"
fi
printf '%s  %s\n' "$sha256" "$archive" | sha256sum -c -
if [ ! -d "$work/linux-$version" ]; then
    tar -xJf "$archive" -C "$work"
fi
kernel_source="$work/linux-$version"
make -C "$kernel_source" defconfig
"$kernel_source/scripts/config" --file "$kernel_source/.config" -e EXT2_FS -e EXT4_FS \
    -d EXT4_USE_FOR_EXT2 -e BLK_DEV_NVME -e AMD_IOMMU -e SATA_AHCI \
    -e DEVTMPFS -e DEVTMPFS_MOUNT -e BLK_DEV_INITRD -e RD_GZIP \
    -d DEBUG_INFO -d DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT -e IKCONFIG -e IKCONFIG_PROC
make -C "$kernel_source" olddefconfig
make -C "$kernel_source" -j"$build_jobs" bzImage
printf 'Guest kernel: %s/arch/x86/boot/bzImage\n' "$kernel_source"
