#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
# The table generators run on the build host. Only target objects enter libLLVM.
set -eu
work=$1
jobs=$2
cmake -S "$work/src/src/llvm-project/llvm" -B "$work/llvm" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$PWD/tools/rust/cmake/tunix.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG -D_GLIBCXX_USE_C99_STDIO=1" \
    -DCMAKE_SYSROOT="$work/sysroot" -DCMAKE_SKIP_RPATH=ON \
    -DLLVM_HOST_TRIPLE=x86_64-unknown-tunix -DLLVM_DEFAULT_TARGET_TRIPLE=x86_64-unknown-tunix \
    -DLLVM_TARGETS_TO_BUILD=X86 -DLLVM_ENABLE_THREADS=ON \
    -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_LIBCXX=OFF \
    -DLLVM_ENABLE_TERMINFO=OFF -DLLVM_ENABLE_ASSERTIONS=OFF \
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_BUILD_LLVM_DYLIB=ON -DLLVM_LINK_LLVM_DYLIB=ON \
    -DLLVM_TABLEGEN="$("$LLVM_CONFIG" --bindir)/llvm-tblgen" \
    -DLLVM_ENABLE_BINDINGS=OFF -DLLVM_ENABLE_WARNINGS=OFF
cmake --build "$work/llvm" --parallel "$jobs" --target LLVM llvm-config

# Rust's build scripts need a runnable llvm-config with the same component
# graph as the target. The NATIVE sub-build provides this without emulation.
if [ ! -x "$work/llvm/NATIVE/bin/llvm-config" ]; then
    cmake --build "$work/llvm" --parallel "$jobs" --target CONFIGURE_LLVM_NATIVE
    cmake --build "$work/llvm/NATIVE" --parallel "$jobs" --target llvm-config
fi
DESTDIR="$work/llvm-install" cmake --install "$work/llvm" --component llvm-headers
