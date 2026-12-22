#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Build the compatible wide variant alongside the narrow variant. Their
# distinct install paths let libncurses-dev ship both header and linker sets.
set -eu
source_dir=$1
destination=$2
mkdir wide
cd wide
# CC_FOR_BUILD follows the port framework's compiler command convention.
build=$($CC_FOR_BUILD -dumpmachine)
"$source_dir/configure" --build="$build" --host=x86_64-unknown-tunix \
    --prefix=/usr --bindir=/usr/bin --sbindir=/usr/sbin --libdir=/usr/lib \
    --with-shared --with-normal --without-debug --without-ada --without-cxx \
    --without-cxx-binding --without-tests --without-progs --with-termlib \
    --disable-stripping --enable-widec --disable-ext-colors --disable-db-install \
    --without-versioned-syms --enable-pc-files --with-pkg-config-libdir=/usr/lib/pkgconfig \
    --disable-overwrite --without-manpages
make
make DESTDIR="$destination" install
