#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export PATH=/usr/bin:/bin HOME="$PWD" TMPDIR=/tmp LC_ALL=C CONFIG_SHELL=/usr/bin/bash
tar -xf /usr/share/toolchain-libtool.tar.xz
cd libtool-2.5.4
while read -r delta; do patch -p1 --batch --fuzz=0 <"/usr/share/$delta"; done </usr/share/toolchain-libtool-series
mkdir "$HOME/obj"
cd "$HOME/obj"
"$CONFIG_SHELL" "$HOME/libtool-2.5.4/configure" --prefix=/usr CC=gcc CXX=g++
# Generated configure and m4 ship together in the Tunix patch set.
set -- am__aclocal_m4_deps= am__configure_deps= lt_aclocal_m4_deps=
make -j"${TUNIX_BUILD_JOBS:-2}" "$@"
make "$@" DESTDIR="$HOME/stage" install
mkdir -p "$HOME/stage/usr/share/licenses/libtool"
cp "$HOME/libtool-2.5.4/COPYING" "$HOME/stage/usr/share/licenses/libtool/"
tar -C "$HOME/stage" -cf /tmp/native-libtool-package.tar usr
sync /tmp/native-libtool-package.tar
echo 'GNU native Libtool build passed'
