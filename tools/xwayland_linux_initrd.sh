#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Extend a disposable Weston latency image with a stacking desktop, distro
# Xwayland and the same glmark2 source and frame counter as the Tunix port.
set -euo pipefail
base=$(realpath "${1:?Weston latency initrd.zst}")
sdk=$(realpath "${2:?extracted Weston and libweston packages}")
archive=$(realpath "${3:?glmark2 source archive}")
out=$(realpath -m "${4:?output directory}")
mkdir -p "$out"
tmp=$(mktemp -d "$out/x11.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
root=$tmp/root
mkdir "$root" "$tmp/glmark2"
zstd -dc "$base" | (cd "$root" && cpio -id --quiet)

sha=$(python3 -c 'import json; print(json.load(open("ports/glmark2/package.json"))["source"]["sha256"])')
printf '%s  %s\n' "$sha" "$archive" | sha256sum -c -
tar -xf "$archive" -C "$tmp/glmark2" --strip-components=1
patch -d "$tmp/glmark2" -p1 <ports/glmark2/patches/0002-report-frames.patch
meson setup "$tmp/build" "$tmp/glmark2" --prefix=/usr --buildtype=release \
    -Dflavors=wayland-glesv2,x11-gl,x11-glesv2,x11-gl-egl
ninja -j"${JOBS:-32}" -C "$tmp/build"
DESTDIR="$root" meson install -C "$tmp/build" --no-rebuild
gcc -O2 tests/xwayland-render/latency.c -o "$root/usr/bin/x11-roundtrip" -lxcb
gcc -O2 tests/xwayland-render/roundtrip.c -o "$root/usr/bin/wayland-roundtrip" -lwayland-client
cp tests/wayland/{Makefile,swaps_main.c,swaps.c,latency.c,latency_load.c,latency_load.h,renderer.h,seat_events.h,window.h} "$tmp"
make -j"${JOBS:-32}" -C "$tmp" wayland-latency wayland-swaps PKG_CONFIG=pkg-config CFLAGS=-O2
install "$tmp/wayland-latency" "$tmp/wayland-swaps" "$root/usr/bin/"

lib=/usr/lib/$(gcc -print-multiarch)
export LD_LIBRARY_PATH="$sdk$lib:$sdk$lib/weston"
dependencies() {
    local dep
    while read -r dep; do
        install -D "$dep" "$root${dep#"$sdk"}"
    done < <(ldd "$1" | awk '/=> \// {print $3} /^[[:space:]]*\// {print $1}')
}
plugins=("$sdk$lib"/libweston-*/xwayland.so)
[[ ${#plugins[@]} == 1 && -f ${plugins[0]} ]] || { echo 'Need a matching Weston Xwayland module.' >&2; exit 1; }
for file in /usr/bin/{Xwayland,x11perf,glxinfo,xkbcomp} "${plugins[0]#"$sdk"}" \
        "$lib"/{weston/desktop-shell.so,libGL.so.1,libGLX_mesa.so.0} \
        /usr/libexec/weston-{desktop-shell,keyboard}; do
    source=$file
    [[ -f "$sdk$file" ]] && source="$sdk$file"
    install -D "$source" "$root$file"
    dependencies "$source"
done
for program in "$root"/usr/bin/{glmark*,x11-roundtrip,wayland-roundtrip,wayland-latency,wayland-swaps}; do
    dependencies "$program"
done
unset LD_LIBRARY_PATH
cp -a "$sdk/usr/share/weston" "$root/usr/share/"
mkdir -p "$root/usr/share/fonts/X11" "$root/root" "$root/var/lib/xkb"
install -dm1777 "$root/tmp" "$root/tmp/.X11-unix"
# Xwayland invokes xkbcomp through the shell. The base image only needs
# BusyBox's multi-call entry point and may not have a /bin/sh link.
[[ -e "$root/bin/sh" ]] || ln -s busybox "$root/bin/sh"
cp -aL /usr/share/X11/locale "$root/usr/share/X11/"
cp -aL /usr/share/fonts/X11/misc "$root/usr/share/fonts/X11/"
cp -aL /etc/fonts "$root/etc/"
cp tests/xwayland-render/bench.sh "$root/x11-benchmark"
cat >> "$root/etc/weston.ini" <<'CONFIG'
[shell]
locking=false
panel-position=none
background-color=0xff112233
CONFIG
# Keep the base kernel, module order, seat and physical output configuration.
# The existing init script waits for /probe and reports its exit to the host.
grep -q -- '--shell=kiosk-shell.so' "$root/init"
sed -i -e 's/--shell=kiosk-shell.so/--shell=desktop-shell.so --xwayland/' \
    -e '/^\/usr\/bin\/weston /i export PATH=/usr/bin:/bin HOME=/root' "$root/init"
cat > "$root/probe" <<'PROBE'
#!/bin/busybox sh
set -eu
for arg in $(busybox cat /proc/cmdline); do
    case "$arg" in xw.samples=*) samples=${arg#*=} ;; esac
done
busybox sleep 1
for sock in /tmp/.X11-unix/X*; do
    if [ -S "$sock" ]; then export DISPLAY=:${sock##*/X}; break; fi
done
glxinfo -B
echo XW_BENCH_READY
busybox sleep 2
busybox sh /x11-benchmark
echo XW_KEYS
x11-roundtrip --keys "$samples"
exec wayland-latency gui "$samples" 0 idle
PROBE
(cd "$root" && find . -print0 | cpio --null -o -H newc --quiet) | zstd -T8 -2 -fq -o "$out/initrd.zst"
