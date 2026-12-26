#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# The image contains the compiler sources and only their locked dependencies.
# No privilege, network, host executable, /proc mount or external toolchain.
set -eu
export HOME=$PWD PATH=/usr/bin:/bin CARGO_HOME=$PWD/.cargo-home
export CARGO_TERM_COLOR=never CARGO_NET_OFFLINE=true
export CXXFLAGS="-D_GLIBCXX_USE_C99_STDIO=1"
export LLVM_CONFIG=/usr/bin/llvm-config
rustc -vV
cargo --version
llvm-config --version --cxxflags --ldflags --link-shared --libs
mkdir build-compiler
cd build-compiler
tar xf /usr/share/rust-compiler.tar
. ./compiler-env.sh
# Only the verbose version line uses this value. Use the genuine short hash
# to distinguish the newly loaded driver from the installed full-hash one.
# CFG_VERSION stays unchanged for the compiler's metadata compatibility check.
export CFG_VER_HASH="$(sed -n '2p' git-commit-info)"
if rustc -vV | grep -Fx "commit-hash: $CFG_VER_HASH"; then exit 1; fi
# Link only the final program against its own sibling driver. A private
# RUNPATH makes fallback to the installed compiler easy to detect.
cargo rustc --release --frozen -j "$TUNIX_BUILD_JOBS" -p rustc-main \
    --features llvm,max_level_info --bin rustc-main -- \
    '-Clink-arg=-Wl,--enable-new-dtags,-rpath,$ORIGIN/deps'
test -s target/release/deps/librustc_driver.so
readelf -d target/release/rustc-main | grep -F '[$ORIGIN/deps]'
export REBUILT_COMPILER=$PWD/target/release/rustc-main
"$REBUILT_COMPILER" --sysroot /usr -vV | grep -Fx "commit-hash: $CFG_VER_HASH"

# Bootstrap build scripts with the installed libraries. The compiler that
# builds the target rlibs is the new one. Scope the unstable flags to this
# library build and exercise the resulting sysroot as an ordinary stable user.
cat > stage-rustc <<'SH'
#!/bin/sh
exec "$REBUILT_COMPILER" --sysroot /usr "$@"
SH
chmod +x stage-rustc
export RUSTC=$PWD/stage-rustc
export CARGO_PROFILE_RELEASE_LTO=off CARGO_PROFILE_RELEASE_PANIC=unwind
export CARGO_TARGET_X86_64_UNKNOWN_TUNIX_RUSTFLAGS="-Cprefer-dynamic -Cembed-bitcode=yes \
    -Zforce-unstable-if-unmarked -Zunstable-options -Cforce-frame-pointers=non-leaf"
target=x86_64-unknown-tunix
cargo build --frozen --manifest-path library/Cargo.toml -p sysroot --features backtrace \
    --release --target "$target" --target-dir std-build -j "$TUNIX_BUILD_JOBS"
unset RUSTC_BOOTSTRAP RUSTC CARGO_TARGET_X86_64_UNKNOWN_TUNIX_RUSTFLAGS
lib="$PWD/sysroot/lib/rustlib/$target/lib"
mkdir -p "$lib"
cp std-build/"$target"/release/deps/*.rlib "$lib/"
cat > selftest.rs <<'RS'
fn main() {
    let worker = std::thread::spawn(|| (1..=100).sum::<usize>());
    assert_eq!(worker.join().unwrap(), 5050);
    assert_eq!(std::env::consts::OS, "tunix");
}
RS
"$REBUILT_COMPILER" --sysroot "$PWD/sysroot" --edition=2024 -O -Clto=thin selftest.rs
readelf -n selftest | grep SHSTK
./selftest
echo 'Rust self-hosted compiler and standard library rebuilt and executed'
echo 'Rust native qualification passed'
