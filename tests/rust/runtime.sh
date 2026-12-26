#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export PATH=/usr/bin:/bin HOME=$PWD
rust-core
rust-runtime
rust-async
rg --version
mkdir -p search/sub
printf 'π = 3.14\n' > search/sub/π.txt
printf 'π = hidden\n' > search/.hidden
printf 'omit.txt\n' > search/.ignore
printf 'π = ignored\n' > search/omit.txt
test "$(rg -j "$TUNIX_BUILD_JOBS" -l 'π' search)" = search/sub/π.txt
test "$(rg -j 1 --mmap -o '[0-9]+\.[0-9]+' search/sub/π.txt)" = 3.14
rg --no-mmap --json '3\.14' search | grep -q '"type":"match"'
rc=0
rg --quiet '^absent$' search || rc=$?
test "$rc" = 1
echo 'Rust native qualification passed'
