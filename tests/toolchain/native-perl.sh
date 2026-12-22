#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
# Keep generated configuration and compiler diagnostics readable after a failed build.
trap 'sync . || true' EXIT
export PATH=/usr/bin:/bin
export HOME="$PWD" TMPDIR=/tmp LC_ALL=C
tar -xf /usr/share/toolchain-perl.tar.xz
cd perl-5.42.0
while read -r delta; do
    patch -p1 --batch --fuzz=0 <"/usr/share/$delta"
done </usr/share/toolchain-perl-series
# Tunix has no system log socket or libc syslog implementation.
/usr/bin/bash ./Configure -des -Dprefix=/usr -Dosname=tunix -Dsh=/usr/bin/bash \
    -Dcc=gcc -Dccflags=-D_GNU_SOURCE -Doptimize=-O2 -Dld=gcc -Dlddlflags=-shared \
    -Dccdlflags=-Wl,--export-dynamic -Dnoextensions=Sys/Syslog \
    -Dman1dir=/usr/share/man/man1 -Dman1ext=1 -Dman3dir=/usr/share/man/man3 -Dman3ext=3perl \
    -Ud_perl_lc_all_uses_name_value_pairs -Ud_perl_lc_all_separator -Ud_perl_lc_all_category_positions_init
make -j"${TUNIX_BUILD_JOBS:-2}"
./perl -Ilib -MFile::Spec -MFile::Temp -MData::Dumper -MGetopt::Long -e 'print "Perl core modules passed\n"'
make DESTDIR="$HOME/stage" install
mkdir -p "$HOME/stage/usr/share/licenses/perl"
cp Copying Artistic "$HOME/stage/usr/share/licenses/perl/"
tar -C "$HOME/stage" -cf /tmp/native-perl-package.tar usr
sync /tmp/native-perl-package.tar
echo 'GNU native Perl build passed'
