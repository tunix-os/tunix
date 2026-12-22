#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# PID 1 for the survey initramfs. Report writes are confined to one GPT partition.
set -eu
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
exec </dev/console >/dev/console 2>&1

show() {
    # Linux mirrors kernel messages to both declared consoles, while a write
    # to /dev/console alone selects one console for PID 1.
    if [ -w /dev/kmsg ]; then
        printf '<5>%s\n' "$1" > /dev/kmsg
    else
        printf '%s\n' "$1"
    fi
}

failed() {
    show "Linux survey stopped. $1"
    sleep 5
    poweroff -f
    exec sleep infinity
}

id=
for option in $(cat /proc/cmdline); do
    case "$option" in tunix_survey=*) id=${option#*=} ;; esac
done
case "$id" in ????????-????-????-????-????????????) ;; *) failed 'Missing survey partition UUID.' ;; esac
case "$id" in *[!0-9a-f-]*) failed 'Invalid survey partition UUID.' ;; esac

while read -r module; do
    insmod "/modules/$module" || failed "Could not load $module."
done < /modules/load-order

# blkid scans every block device, including duplicated cloned sticks.
# The initial read-only mount checks both identity and the per-image marker.
attempt=0
while [ "$attempt" -lt 20 ]; do
    devices=$(blkid -c /dev/null -t "PARTUUID=$id" -o device || true)
    if [ -n "$devices" ]; then
        set -- $devices
        [ "$#" = 1 ] || failed 'Multiple devices have the survey PARTUUID.'
        break
    fi
    attempt=$((attempt + 1))
    sleep 1
done
[ -n "$devices" ] && [ -b "$1" ] || failed 'Survey partition was not found.'
mount -t ext4 -o ro,nodev,nosuid,noexec,noload "$1" /results || failed 'Cannot read the survey ext2 partition.'
if [ -L /results/etc ] || [ -L /results/etc/tunix-survey-id ] ||
   [ ! -f /results/etc/tunix-survey-id ] || [ "$(cat /results/etc/tunix-survey-id)" != "$id" ] ||
   [ ! -d /results/surveys ] || [ -L /results/surveys ]; then
    umount /results
    failed 'Survey marker or results directory did not match.'
fi
mount -o remount,rw,nodev,nosuid,noexec /results || failed 'Cannot make the survey partition writable.'
if ! /bin/survey-linux /results/surveys; then
    umount /results
    failed 'Report is incomplete.'
fi
umount /results || failed 'Could not unmount the results partition.'
show 'Linux survey complete. Safe to remove the USB stick.'
sleep 2
poweroff -f
exec sleep infinity
