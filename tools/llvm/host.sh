#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
# The build host runs the table generators, cross compiler and LTO linker.
# No host libraries or binaries from this tree are staged in the target image.
set -eu
work=$1
jobs=$2
cmake -S "$work/src/llvm" -B "$work/host" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-22 -DCMAKE_CXX_COMPILER=clang++-22 \
    -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" \
    -DLLVM_ENABLE_PROJECTS='clang;lld' -DLLVM_TARGETS_TO_BUILD='X86' \
    -DLLVM_APPEND_VC_REV=OFF -DLLVM_ENABLE_LLD=OFF -DLLVM_PARALLEL_LINK_JOBS=2 -DLLVM_ENABLE_ZLIB=ON \
    -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_INCLUDE_TESTS=OFF \
    -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_ENABLE_BINDINGS=OFF \
    -DLLVM_ENABLE_WARNINGS=OFF -DLLVM_BUILD_LLVM_DYLIB=ON -DLLVM_LINK_LLVM_DYLIB=ON
cmake --build "$work/host" --parallel "$jobs" --target \
    llvm-tblgen clang-tblgen llvm-config llvm-ar llvm-ranlib llvm-nm llvm-objcopy llvm-readobj \
    llvm-objdump llvm-strip llvm-readelf llvm-profdata clang clang-resource-headers libclang lld
# The trap-only CFI checks still depend on compiler-rt's resource file.
resource=$("$work/host/bin/clang" -print-resource-dir)
install -Dm644 "$work/src/compiler-rt/lib/cfi/cfi_ignorelist.txt" "$resource/share/cfi_ignorelist.txt"
