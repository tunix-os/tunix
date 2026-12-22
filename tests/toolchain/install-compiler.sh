#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export PATH=/usr/bin:/bin
cd /usr/share/toolchain-repository
tpkg install repo pubkey gcc make coreutils
test ! -e /usr/share/make-upgrade-test
tpkg upgrade upgrade pubkey
test "$(tpkg owner /usr/share/make-upgrade-test)" = make
test "$(tpkg owner /usr/lib/crt1.o)" = tunix-devel
test "$(tpkg owner /usr/bin/gcc)" = gcc
/usr/bin/native-build
