#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export PATH=/usr/bin:/bin
test ! -e /usr/bin/rustc
test ! -e /usr/bin/elfx86exts
tpkg add /usr/share/*.tpkg
if test -f /usr/share/elfx86exts.tpkg; then
    test ! -e /usr/bin/rustc
    set -- elfx86exts:elfx86exts
else
    set -- rustc:rustc cargo:cargo rg:ripgrep
fi
for pair in "$@"; do
    test "$(tpkg owner /usr/bin/${pair%:*})" = "${pair#*:}"
done
echo 'Rust package transaction and installed ownership passed'
# Drop groups and all three UID/GID slots before compiling anything.
exec /usr/bin/rust-user-test
