#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
# Build tools *for* Tunix with the stage-one Linux compiler. Cargo compiles
# proc macros and build scripts for Linux. Never run the target as a probe.
set -eu
work=$1
jobs=$2
root=$PWD
target=x86_64-unknown-tunix
# A source distribution has no .git. Never report the enclosing Tunix
# checkout's revision as rustfmt's or Clippy's upstream version.
export GIT_CEILING_DIRECTORIES="$work"
export TUNIX_LLVM_BUILD="$work/llvm"
export LLVM_CONFIG="$root/tools/rust/llvm-config-cross"
cd "$work/src"
. "$root/tools/rust/compiler-env.sh"

build() {
    directory=$1
    shift
    "$RUST_HOST_CARGO" build --release --frozen -j "$jobs" --target "$target" --target-dir "$work/$directory" "$@"
}

# The three workspaces differ in feature unification. The tools link to the
# exact driver built here instead of installing a second private compiler.
build native -p rustc-main --features llvm,max_level_info
build cargo-target --manifest-path src/tools/cargo/Cargo.toml -p cargo --bin cargo \
    --features vendored-libgit2
export DOC_RUST_LANG_ORG_CHANNEL=stable
export CARGO_TARGET_X86_64_UNKNOWN_TUNIX_RUSTFLAGS="$CARGO_TARGET_X86_64_UNKNOWN_TUNIX_RUSTFLAGS \
-L$work/native/$target/release/deps -L$work/native/release/deps -Lnative=$work/llvm/lib"
build tool-target -p rustdoc-tool -p clippy -p rustfmt-nightly \
    --bin rustdoc_tool_binary --bin clippy-driver --bin cargo-clippy --bin rustfmt --bin cargo-fmt
