#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
# Stage a private GNU/Linux runtime for qualification. No install to the host.
set -eu
root=$1
cache=$root/downloads
archive=glibc-2.43.tar.xz
sha=d9c86c6b5dbddb43a3e08270c5844fc5177d19442cf5b8df4be7c07cd5fa3831
mkdir -p "$cache"
if ! test -e "$cache/$archive"; then
    partial=$(mktemp "$cache/.glibc.XXXXXXXX")
    trap 'rm -f "$partial"' EXIT
    curl -fsSL --retry 3 "https://ftp.gnu.org/gnu/glibc/$archive" -o "$partial"
    printf '%s  %s\n' "$sha" "$partial" | sha256sum --check --status
    mv "$partial" "$cache/$archive"
fi
printf '%s  %s\n' "$sha" "$cache/$archive" | sha256sum --check
mkdir -p "$root/gnu"
if ! test -d "$root/gnu/src"; then
    staging=$(mktemp -d "$root/gnu/.glibc.XXXXXXXX")
    tar --strip-components=1 -xJf "$cache/$archive" -C "$staging"
    mv "$staging" "$root/gnu/src"
fi
arch=$root/gnu/src/sysdeps/unix/sysv/linux/x86_64
install -m 644 tools/lx/glibc/dl-map-segments.h include/tunix/linux_loader.h "$arch"
# Keep the generic implementation pristine. The x86-64 overlay reuses
# upstream file actions and changes just the fork and error handoff.
patch -s -o "$arch/spawni.c.new" "$arch/../spawni.c" < tools/lx/glibc/spawn.patch
mv "$arch/spawni.c.new" "$arch/spawni.c"
# A weak, optional transport hook in libc's existing cancellation boundary.
# Sysdeps overrides take precedence over the upstream NPTL source.
patch -s -o "$arch/cancellation.c.new" "$root/gnu/src/nptl/cancellation.c" < tools/lx/glibc/transport.patch
mv "$arch/cancellation.c.new" "$arch/cancellation.c"
mkdir -p "$root/gnu/obj"
cd "$root/gnu/obj"
../src/configure --prefix=/usr --libdir=/lib --enable-cet --disable-werror \
    CFLAGS="-O2 -g -fcf-protection=full"
