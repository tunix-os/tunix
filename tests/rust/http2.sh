#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
set -eu
trap 'echo network qualification failed' EXIT
export HOME=$PWD PATH=/usr/bin:/bin CARGO_HOME=$PWD/.cargo
export CARGO_TERM_COLOR=never CARGO_BUILD_JOBS=$TUNIX_BUILD_JOBS CARGO_NET_RETRY=0
export CARGO_HTTP_CAINFO=/etc/ssl/test-peer.pem
mkdir -p .cargo src
cat >.cargo/config.toml <<'CONFIG'
[source.crates-io]
replace-with = "test"
[source.test]
registry = "sparse+https://10.0.2.2:@PORT@/index/"
CONFIG
cat >Cargo.toml <<'TOML'
[package]
name = "transport-check"
version = "0.0.1"
edition = "2021"
[dependencies]
tunix-example = "0.1.0"
TOML
echo 'fn main() { assert_eq!(tunix_example::answer(),42); }' >src/main.rs
cargo -Vv
cargo fetch --target x86_64-unknown-tunix
cargo run --frozen
trap - EXIT
echo cargo-http2 qualification passed
