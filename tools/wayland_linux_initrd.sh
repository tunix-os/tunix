#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Add the distro's Weston DRM backend and the common benchmark client to R0's initramfs.
set -euo pipefail
base=${1:?R0 initrd.zst}
sdk=$(realpath "${2:?extracted Weston and libweston distro packages}")
seatd=$(realpath "${3:?seatd executable}")
kver=${4:?module version matching R0 kernel}
out=$(realpath -m "${5:?output directory}")
mkdir -p "$out"
root=$(mktemp -d "$out/root.XXXXXX")
trap 'rm -rf "$root"' EXIT
zstd -dc "$base" | (cd "$root" && cpio -id --quiet)
lib=/usr/lib/$(gcc -print-multiarch)
export LD_LIBRARY_PATH="$sdk$lib:$sdk$lib/weston"
elf() {
    install -D "$1" "$root$2"
    local dep
    while read -r dep; do
        install -D "$dep" "$root${dep#"$sdk"}"
    done < <(ldd "$1" | awk '/=> \// {print $3} /^[[:space:]]*\// {print $1}')
}
cp tests/wayland/{Makefile,swaps.c,latency.c,latency_load.c,latency_load.h,renderer.h,seat_events.h,window.h} "$out"
make -j32 -C "$out" wayland-latency PKG_CONFIG=pkg-config CFLAGS=-O2
elf "$out/wayland-latency" /probe
elf "$sdk/usr/bin/weston" /usr/bin/weston
elf "$seatd" /bin/seatd
elf /usr/bin/udevadm /bin/udevadm
elf /usr/lib/systemd/systemd-udevd /bin/udevd
for plugin in libweston-14/{drm-backend,gl-renderer} weston/kiosk-shell; do
    elf "$sdk$lib/$plugin.so" "$lib/$plugin.so"
done
mkdir -p "$root/usr/share" "$root/etc" "$root/run" "$root/usr/lib/udev/rules.d"
mkdir -p "$root/usr/share/X11"
cp -aL /usr/share/X11/xkb "$root/usr/share/X11/"
cp -a /usr/share/libinput "$root/usr/share/"
cp /usr/lib/udev/rules.d/{50-udev-default,60-input-id,70-uaccess,71-seat}.rules "$root/usr/lib/udev/rules.d/"
printf 'root:x:0:0:root:/root:/bin/sh\n' > "$root/etc/passwd"
printf 'root:x:0:\nvideo:x:44:\ninput:x:104:\n' > "$root/etc/group"
cat > "$root/etc/weston.ini" <<'CONFIG'
[output]
name=Virtual-1
mode=1920x1080@60
CONFIG
sed -i '/^\/draw$/,$d' "$root/init"
for mod in evdev atkbd ahci sd_mod; do
    while read -r op file _; do
        [[ $op == insmod ]] || continue
        name=$(basename "$file" .zst)
        if [[ $file == *.zst ]]; then zstd -dc "$file" > "$root/$name"; else cp "$file" "$root/$name"; fi
        echo "busybox insmod /$name" >> "$root/init"
    done < <(modprobe -S "$kver" --show-depends "$mod")
done
cat >> "$root/init" <<'INIT'
busybox mount -t tmpfs tmpfs /run
busybox mkdir -p /run/user /dev/shm
busybox chmod 700 /run/user
export XDG_RUNTIME_DIR=/run/user WAYLAND_DISPLAY=wayland-0
export LIBSEAT_BACKEND=seatd SEATD_VTBOUND=0
/bin/udevd --daemon
/bin/udevadm trigger --action=add
/bin/udevadm settle
/bin/seatd &
busybox sleep 1
/usr/bin/weston --backend=drm-backend.so --shell=kiosk-shell.so --config=/etc/weston.ini --idle-time=0 --socket=wayland-0 &
weston_pid=$!
while ! busybox test -S /run/user/wayland-0; do
    kill -0 "$weston_pid" || { busybox poweroff -f; exit 1; }
    busybox sleep 1
done
load=legacy
samples=1000
workers=0
keys=0
for arg in $(busybox cat /proc/cmdline); do
    case "$arg" in
        w9.load=*) load=${arg#*=} ;;
        w9.samples=*) samples=${arg#*=} ;;
        w9.workers=*) workers=${arg#*=} ;;
        w9.keys=1) keys=1 ;;
    esac
done
if [ "$load" = io ]; then
    busybox mkdir -p /w9-data
    for count in 1 2 3 4 5; do
        busybox test -b /dev/sda && break
        busybox sleep 1
    done
    if ! busybox mount -t ext4 /dev/sda /w9-data; then
        echo W9_MOUNT_FAILED
        busybox poweroff -f
        exit 1
    fi
    export LATENCY_IO_DIRECTORY=/w9-data
fi
if [ "$keys" = 1 ]; then
    busybox mkdir -p /trace
    # Reserve space for all three scan bytes per press on any one CPU.
    trace_kib=$((64 + ((samples + 64) * 6 * 128 + 1023) / 1024))
    if ! (busybox mount -t tracefs tracefs /trace &&
          echo 0 > /trace/tracing_on &&
          echo "$trace_kib" > /trace/buffer_size_kb &&
          echo mono > /trace/trace_clock &&
          echo 'p:ps2_irq i8042_interrupt' > /trace/kprobe_events &&
          echo 'p:ps2_byte serio_interrupt data=%si:u8' >> /trace/kprobe_events &&
          echo 1 > /trace/events/kprobes/ps2_irq/enable &&
          echo 1 > /trace/events/kprobes/ps2_byte/enable &&
          echo 1 > /trace/tracing_on); then
        echo KEYLAT_TRACE_FAILED
        busybox cat /trace/trace_clock /trace/error_log
        busybox poweroff -f
        exit 1
    fi
    set -- keys "$samples" "$workers" "$load"
elif [ "$load" = legacy ]; then
    set --
else
    set -- gui "$samples" "$workers" "$load"
fi
if LATENCY_GPU_RENDERER=virgl /probe "$@"; then echo W4_CLIENT_EXIT_OK; fi
if [ "$keys" = 1 ]; then
    echo 0 > /trace/tracing_on
    busybox cat /trace/trace
fi
kill -TERM "$weston_pid"
wait "$weston_pid"
busybox poweroff -f
INIT
(cd "$root" && find . -print0 | cpio --null -o -H newc --quiet) | zstd -T8 -2 -fq -o "$out/initrd.zst"
