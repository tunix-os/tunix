#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
# Build native Clang with its matching cross driver and the installed GNU
# C++ ABI. Keep the native tools independent of Rust's private LLVM release.
set -eu
source=$1
host=$2/bin
export TUNIX_GNU_PREFIX=$3
jobs=$4
scripts=$(dirname "$0")
unset CC CXX LD AR RANLIB NM STRIP CFLAGS CXXFLAGS LDFLAGS CPPFLAGS

cmake -S "$source/llvm" -B "native" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$scripts/tunix.cmake" -DCMAKE_INSTALL_PREFIX=/usr/lib/llvm-23 \
    -DCMAKE_C_COMPILER="$host/clang" -DCMAKE_CXX_COMPILER="$host/clang++" \
    -DCMAKE_AR="$host/llvm-ar" -DCMAKE_RANLIB="$host/llvm-ranlib" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH=ON -DCMAKE_SYSROOT="$TUNIX_SYSROOT" \
    -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" \
    -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG -D_GLIBCXX_USE_C99_STDIO=1" \
    -DLLVM_HOST_TRIPLE=x86_64-unknown-tunix -DLLVM_DEFAULT_TARGET_TRIPLE=x86_64-unknown-tunix \
    -DLLVM_ENABLE_PROJECTS='clang;lld' -DLLVM_TARGETS_TO_BUILD=X86 \
    -DLLVM_APPEND_VC_REV=OFF -DLLVM_ENABLE_THREADS=ON -DLLVM_PARALLEL_LINK_JOBS=2 \
    -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_ASSERTIONS=OFF \
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_BUILD_LLVM_DYLIB=ON -DLLVM_LINK_LLVM_DYLIB=ON -DCLANG_LINK_CLANG_DYLIB=ON \
    -DLLVM_NATIVE_TOOL_DIR="$host" -DLLVM_TABLEGEN="$host/llvm-tblgen" \
    -DCLANG_TABLEGEN="$host/clang-tblgen" -DLLVM_ENABLE_BINDINGS=OFF -DLLVM_ENABLE_WARNINGS=OFF
cmake --build "native" --parallel "$jobs" --target clang clang-resource-headers lld \
    llvm-config llvm-ar llvm-ranlib llvm-nm llvm-objcopy llvm-readobj llvm-objdump llvm-size \
    llvm-as llvm-dis llvm-link llvm-profdata llvm-strip llvm-readelf llvm-symbolizer \
    libclang opt llc
install -Dm644 "$source/compiler-rt/lib/cfi/cfi_ignorelist.txt" native/lib/clang/23/share/cfi_ignorelist.txt
