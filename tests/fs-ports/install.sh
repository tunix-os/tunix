#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Install from the live source into the second, initially empty NVMe namespace.
set -eu
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
cmake -P /usr/share/cmake-process-test.cmake
dest=/mnt/install
case "$2" in ext2|ext4) ;; *) exit 2 ;; esac
printf 'label: gpt\n,%sM,L\n,300M,U\n' "$3" | sfdisk --wipe never --wipe-partitions never tunix:disk1
mkfs."$2" -q -F -L TUNIX tunix:disk1p1
mkfs.fat -F 32 -s 1 -n TUNIXESP tunix:disk1p2
mkdir -p "$dest"
mount -t "$2" disk1p1 "$dest"
# Copy the installation tree, excluding mounted devices, recovery and scratch.
cp -a /bin /sbin /etc /lib /usr /var /home /root "$dest/"
mkdir -p "$dest"/boot/efi "$dest"/dev "$dest"/proc "$dest"/sys "$dest"/tmp \
    "$dest"/mnt "$dest"/run "$dest"/recovery
chmod 1777 "$dest/tmp"
mv "$dest/usr/share/install-tunix.elf" "$dest/boot/tunix.elf"
mount -t fat32 disk1p2 "$dest/boot/efi"
test "$(grub-probe --target=device "$dest/boot")" = tunix:disk1p1
test "$(grub-probe --target=device "$dest/boot/efi")" = tunix:disk1p2
# The copied fstab names the live source. Preserve its policy and other rows
# while selecting the freshly formatted installation filesystem on next boot.
root_uuid=$(grub-probe --target=fs_uuid "$dest/boot")
test -n "$root_uuid"
sed -E "s@^[^#[:space:]]+([[:space:]]+/[[:space:]])@UUID=$root_uuid\1@" \
    "$dest/etc/fstab" >"$dest/etc/fstab.new"
mv "$dest/etc/fstab.new" "$dest/etc/fstab"
mkdir -p "$dest/boot/grub"
grub-mkconfig --root-directory="$dest" -o "$dest/boot/grub/grub.cfg"
grub-script-check "$dest/boot/grub/grub.cfg"
# GRUB's ext2 module also implements the ext4 reader.
grub-install --target=x86_64-efi --efi-directory="$dest/boot/efi" \
    --boot-directory="$dest/boot" --removable --no-nvram --fonts= --locales= \
    --modules='part_gpt search search_fs_uuid fat ext2 multiboot2 all_video'
test -s "$dest/boot/efi/EFI/BOOT/BOOTX64.EFI"
echo "$1" >"$dest/etc/installed-wave9"
umount "$dest/boot/efi"
umount "$dest"
echo 'Native GRUB installation passed'
