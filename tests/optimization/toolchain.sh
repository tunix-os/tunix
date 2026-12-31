#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

set -eu
export HOME=$PWD PATH=/usr/bin:/bin
gcc --version
rustc -vV

# A slim LTO archive has no machine-code fallback. Reading its C member in
# a C++ link exercises the installed compiler plugin as well as both drivers.
cat > count.c <<'EOF'
unsigned count(unsigned x) {
    unsigned n = 0;
    while (x) {
        x &= x - 1;
        ++n;
    }
    return n;
}
EOF
cat > main.cpp <<'EOF'
#include <cstdio>
#include <cstdlib>
extern "C" unsigned count(unsigned);
int main(int argc, char** argv) {
    if (argc != 2)
        return 1;
    std::printf("%u\n", count(std::strtoul(argv[1], nullptr, 10)));
}
EOF
build() {
    set -- -O2 "-flto=$TUNIX_BUILD_JOBS" -fno-fat-lto-objects "-fprofile-prefix-path=$PWD" "$@"
    gcc "$@" -c count.c -o count.o
    gcc-ar rcs libcount.a count.o
    g++ "$@" -c main.cpp -o main.o
    g++ "$@" main.o libcount.a -o count
    readelf -n count | grep SHSTK
}
mkdir profiles
build -fprofile-generate=profiles
test "$(./count 255)" = 8
test -s profiles/main.gcda
test -s profiles/count.gcda
build -fprofile-use=profiles -Werror=missing-profile -Werror=coverage-mismatch
test "$(./count 65537)" = 2

# Rust performs its own whole-crate optimization before the native final
# link. Never pass LLVM bitcode to the GCC LTO plugin.
cat > check.rs <<'EOF'
fn main() {
    let n: u32 = std::env::args().nth(1).unwrap().parse().unwrap();
    println!("{}", n.count_ones());
}
EOF
rustc --edition=2021 -C opt-level=2 -C embed-bitcode=yes -C lto=fat check.rs
readelf -n check | grep SHSTK
test "$(./check 65537)" = 2
