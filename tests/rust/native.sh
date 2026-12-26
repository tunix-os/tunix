#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export HOME=$PWD PATH=/usr/bin:/bin CARGO_HOME=$PWD/.cargo-home
export CARGO_TERM_COLOR=never CARGO_NET_OFFLINE=true CARGO_BUILD_JOBS=$TUNIX_BUILD_JOBS
rustc -vV
test "$(rustc --print sysroot)" = /usr
cargo --version
rustdoc --version
rustfmt --version
cargo clippy --version
llvm-config --version --host-target
cargo new --vcs none --bin demo
cd demo
cargo new --vcs none --lib macros
cat >> macros/Cargo.toml <<'EOF_MACRO'

[lib]
proc-macro = true
EOF_MACRO
cat > macros/src/lib.rs <<'RS'
extern crate proc_macro;
use proc_macro::TokenStream;

#[proc_macro]
pub fn sum(_input: TokenStream) -> TokenStream {
    "42usize".parse().unwrap()
}
RS
echo 'macros = { path = "macros" }' >> Cargo.toml
cat > build.rs <<'RS'
fn main() {
    assert_eq!(std::env::var("HOST").unwrap(), "x86_64-unknown-tunix");
    println!("cargo:rustc-env=DEMO_OS={}", std::env::consts::OS);
}
RS
cat > src/main.rs <<'RS'
/// Compute on a native thread.
fn answer() -> usize {
    std::thread::spawn(|| macros::sum!()).join().unwrap()
}

fn main() {
    assert_eq!(env!("DEMO_OS"), "tunix");
    assert_eq!(answer(), 42);
}

#[test]
fn smoke() {
    main()
}
RS
cargo generate-lockfile --offline
cargo fmt --all
cargo fmt --all --check
cargo clippy --frozen --all-targets -- -D warnings
cargo test --frozen
cargo run --release --frozen
cargo doc --frozen --no-deps --document-private-items
test -s target/doc/demo/index.html
readelf -n target/release/demo | grep SHSTK
# Build a fresh project consuming the actual packaged Tunix SDK and patched
# crates. The caller's Cargo home is empty and has no implicit registry access.
cd ..
cargo new --vcs none --bin local
cd local
cat >> Cargo.toml <<'TOML'
tunix = { path = "/usr/share/tunix/rust/tunix" }
getrandom = "=0.3.4"
rayon = "=1.11.0"
TOML
cat > src/main.rs <<'RS'
use rayon::prelude::*;
use tunix::Channel;
fn main() {
    let (tx, rx) = Channel::pair(false).unwrap();
    let value = getrandom::u64().unwrap().to_ne_bytes();
    tx.send(&value).unwrap();
    let mut data = [0; 8];
    assert_eq!(rx.receive(&mut data).unwrap(), data.len());
    assert_eq!(value, data);
    assert_eq!((0..1000usize).into_par_iter().sum::<usize>(), 499500);
    println!("Native Cargo SDK: Tunix channels, randomness and Rayon passed");
}
RS
cargo --config /usr/share/tunix/rust/.cargo/config.toml generate-lockfile --offline
cargo --config /usr/share/tunix/rust/.cargo/config.toml run --frozen
rg --version
# The extracted toolchain image also includes a portable, independently
# vendored project. The package-install image tests only the archive closure.
if [ -f /usr/share/ripgrep-src.tar ]; then
    cd ..
    mkdir search
    cd search
    tar xf /usr/share/ripgrep-src.tar
    cargo --config "$PWD/dependencies/.cargo/config.toml" build --frozen --release
    readelf -n target/release/rg | grep SHSTK
    test "$(target/release/rg --files-with-matches '^name = "ripgrep"$' Cargo.toml)" = Cargo.toml
    echo 'Native Cargo SDK: rebuilt and ran ripgrep from a portable source export'
fi
echo 'Rust native qualification passed'
