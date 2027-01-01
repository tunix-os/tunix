# Native Rust and Cargo {#rust_toolchain}

Use `x86_64-unknown-tunix` for applications, libraries and the compiler itself.
This is a Unix target with `cfg(target_os = "tunix")`. It uses Tunix libc,
the native ELF loader and the same CPU contract as the C and C++ SDK.

## Choose a toolchain

| Goal | Build on Linux | Result |
| --- | --- | --- |
| Compile on the host and run on Tunix | `make -j32 rust-cross` | `rustc-tunix`, `cargo-tunix` and `vendor-tunix` under `build/rust/bin/`, with a private sysroot |
| Prepare native compiler packages | `make -j32 rust-packages` | Archives in the host package cache and a portable set with a digest index in `build/rust/packages/` |
| Install just a search utility | Use the `ripgrep` archive from that directory | `/usr/bin/rg` runs without a Rust compiler or a separate Rust runtime package |
| Build the optional instruction inspector | `make -j32 port-build PORT=elfx86exts` | A standalone [Cargo port](#cargo-ports) in the host package cache |

Demo and live USB include all ten packages listed below. Their normal build
uses the same resolver and offline locks as the other ports. It never starts
a compiler bootstrap. If a saved product is missing, restore the archives or
run `rust-deps` and `rust-packages` explicitly.

`RUST_DIR` selects the workspace, by default `$(BUILD_DIR)/rust`. Use absolute
paths for overrides and keep a workspace at its original location. The compiler
and Cargo build scripts record paths in their build trees. Only the packages
and `index.json` need to travel to another image builder. Set `RUST_PRODUCTS`
to the directory containing that set. A checkout with a populated package
cache needs neither the compiler tree nor a separate copy of the archives.

## Prepare the Linux host

Start with the [development tools](development.md) and the
[GNU cross compiler and saved native products](native-toolchain.md#building-the-native-seed).
Keep the cross prefix and native products when cleaning old images.
Only a checkout missing these prerequisites needs the GNU seed build.

| Input | Requirement |
| --- | --- |
| Bootstrap tools | x86-64 Linux Rust 1.93.x or 1.94.x with Cargo. Override the commands with `RUST_HOST_RUSTC` and `RUST_HOST_CARGO`. |
| Host LLVM | LLVM 21.1.8 development files, shared library and TableGen. `RUST_HOST_LLVM_CONFIG` defaults to `llvm-config-21`. |
| C bindings | Clang, libclang and bindgen CLI with Prettyplease. The tested combination uses `clang-22` and bindgen 0.72.1. Select executables with `CLANG` and `BINDGEN`. |
| Other build tools | Python 3.12 or later, Ninja, CMake, patch, GNU tar, curl, pkg-config and the normal ports tools |
| Target prerequisites | Tunix GCC and binutils under `$(GNU_PREFIX)/bin`. `make -j32 rust-deps` resolves target packages into a separate production workspace. Set `RUST_PACKAGES` to an existing directory of staged package roots to reuse those instead. |

```sh
make -j32 rust-deps
make -j32 rust-cross
build/rust/bin/rustc-tunix --print cfg
make -j32 rust-packages
```

`ports/rust/sources.json` pins the Rust source distribution and ripgrep.
The distribution includes LLVM and vendored crates. Additional crates for
ripgrep come from its release lockfile. The build checks download hashes
before extraction, applies versioned patches without fuzz, and records
checksums of the patched files. The upstream lockfiles keep their registry
checksums.

Set `RUST_OFFLINE=1` for a Rust build with a populated `build/rust/dist/`.
A missing archive then fails instead of being fetched. For the separate C
package preparation step, use `TPKG_BINARY_ONLY=1` to require cached binaries.
The compiler cache key includes the bootstrap tool versions, target interface,
patches and generated bindings. Refreshing libc in the linker's sysroot is
independent of compiling LLVM. Package reuse requires the complete set of
archive digests and compatible providers for the imported symbols.

## Cross-compile an application

```sh
mkdir -p build/rust/example
printf '%s\n' 'fn main() { println!("{}", std::env::consts::OS); }' > build/rust/example/main.rs
build/rust/bin/rustc-tunix --edition=2024 -O build/rust/example/main.rs -o build/rust/example/hello
readelf -Wln build/rust/example/hello
```

Expect `/lib/ld-tunix.so` and the SHSTK property. Transfer the binary to
Tunix with its required shared libraries. A host-side Cargo invocation
builds build scripts and procedural macros for Linux. It uses the Tunix
compiler and linker for the final program. The wrapper refuses to execute
a Tunix program on the host.

```sh
build/rust/bin/cargo-tunix build --frozen --release -j32 \
    --manifest-path tests/rust/Cargo.toml --target-dir build/rust/example/target
build/rust/bin/cargo-tunix doc --frozen --no-deps -j32 -p tunix -p tunix-sys \
    --manifest-path tests/rust/Cargo.toml --target-dir build/rust/example/target
```

## Bring another project

The cross wrapper uses the compiler's offline Cargo directory source by
default. For a different dependency graph, export the project's own lockfile
to a fresh directory.

```sh
config=$(build/rust/bin/vendor-tunix tests/rust/Cargo.lock build/rust/example/deps)
build/rust/bin/cargo-tunix --config "$config" build --frozen --release -j32 \
    --manifest-path tests/rust/Cargo.toml --target-dir build/rust/example/isolated
```

`vendor-tunix` copies the reviewed Tunix versions when the package and
upstream checksum match. By default it looks only in local sources and
the archive cache. Pass `--fetch` to download missing crates.io archives
verified against the lockfile. `RUST_OFFLINE=1` forbids downloads even then.

For a native build, copy the export, the project including its lockfile
and any path dependencies to Tunix. Run `cargo --config /path/to/export/.cargo/config.toml build --frozen`
from the project. Keep host and target build outputs separate.

The exporter rejects Git and alternate registry dependencies. New versions
of system-facing crates can require a new port. Review code that embeds
syscall numbers, assumes Linux layouts or requires procfs.

## Cargo ports

The optional [elfx86exts](https://github.com/pkgw/elfx86exts) port inspects
machine code without running the input. From a prepared cross workspace:

```sh
make -j32 port-build PORT=elfx86exts
make -j32 test-elfx86exts-uefi
```

The build prints the path to the `.tpkg`. Transfer it to Tunix and install
with `tpkg add` as an administrator. The program only needs the system runtime
and `libgcc-s1`. Use `elfx86exts /usr/bin/rg` or `elfx86exts /lib/libc.so.1`.
The summary includes instructions from optional runtime dispatch paths.
An instruction's presence alone cannot establish the minimum CPU requirement.

| Cargo recipe input | Use |
| --- | --- |
| `build_system: cargo` | Build with the prepared Linux-hosted compiler, the port's own C SDK and an isolated Cargo home. Select a different prepared workspace with `RUST_CROSS_DIR`. |
| `Cargo.lock` | A reviewed recipe lock overrides the release lock when the Tunix port changes dependencies. Cargo runs with `--frozen`. |
| `crates/<name>-<version>.patch` | Patch a private copy of a locked crate. The compiler's vendor directory stays unchanged. |
| `install_files` | Select release binaries under `target/x86_64-unknown-tunix/release/`. Package checks cover native ELF, SHSTK, dependencies and ownership. |

## Install and use the native tools

On demo and live USB the following packages are installed already. On an
existing machine with the GNU development environment and the other runtime
dependencies, copy the desired archives into an otherwise empty directory.
As an administrator, use one local
[package transaction](tpkg.md#local-package-transactions) to install the set.

```sh
tpkg add /home/rust-packages/*.tpkg
tpkg owner /usr/bin/rustc
```

| Packages | Contents |
| --- | --- |
| `rustc`, `libstd-rust-1.94`, `libstd-rust-dev` | Compiler, rustdoc, driver, paired standard library, rlibs and metadata |
| `libllvm21`, `llvm-21-dev` | Native X86 LLVM backend. The development package supplies headers and llvm-config for rebuilding rustc. |
| `cargo`, `rustfmt`, `rust-clippy` | Native project manager, formatter and linter |
| `tunix-rust-dev` | Raw ABI and owned descriptor crates with a tested offline vendor directory |
| `ripgrep` | Parallel text search, including buffered and memory-mapped input |

Rust metadata and the compiler driver are version-specific. Upgrade their
paired packages together. Keep the application ABI boundary in C for
independently upgraded libraries.

Build as a regular user in a writable directory. A project without third-party
dependencies needs no registry.

```sh
cargo new --vcs none hello
cd hello
cargo generate-lockfile --offline
cargo test --frozen
cargo run --release --frozen
```

For native APIs, add the following dependency under `[dependencies]`.

```toml
tunix = { path = "/usr/share/tunix/rust/tunix" }
```

Pass `--config /usr/share/tunix/rust/.cargo/config.toml` immediately after
`cargo` for both lockfile generation and builds using this vendor directory.
The directory contains the dependency closure of the SDK examples, not a
mirror of crates.io.

## Runtime contracts

| Interface | Tunix implementation |
| --- | --- |
| Code generation | x86-64-v3 plus the Tunix extensions. LLVM emits the CET return-protection property on target objects. The linker produces position-independent ELF. The loader and kernel enforce [shadow stacks](x86-execution.md). |
| FFI | Bindgen reads only the target SDK and Clang's intrinsic headers. C layout probes compiled with target GCC check the Rust views of structures, unions, constants and typedefs. Do not unwind across an ordinary C or C++ callback. |
| Threads and unwinding | Native pthreads, ELF TLS, guarded stacks and the shared GCC unwinder. Parallelism takes the calling thread's eligible CPUs into account. |
| Synchronization | The standard library uses atomic fast paths and [adaptive private waits](pthread-runtime.md#private-wait-words). Lock contention and event waits use distinct hints. Signals preserve the original monotonic timeout. |
| Files and children | Native descriptors, VFS and libc. Eligible commands use POSIX spawn. The loader supplies the executable path through the auxiliary vector. |
| Networking | TCP and UDP use libc and [network-srv](network-direct.md). Mio uses event sets and eventfd. A positive short transfer can end a shared-memory batch. Drain to would-block before waiting for another edge. |
| Native authority | `tunix-sys` exposes the raw ABI. `tunix` owns channel, listener, scope and shared-memory descriptors. Handle duplication, mapping lifetime, rights reduction and capability mode follow [native IPC](ipc.md) and [confinement](confinement.md). |

## Qualification

Run guests one at a time. The native build tests drop supplementary groups
and switch to UID/GID 1000 before compiling. On the 9950X use 24 guest
CPUs and jobs. Override the guest count with `RUST_GUEST_JOBS` where needed.

| Make target | What it verifies |
| --- | --- |
| `test-rust-tools` | Host wrappers, cross documentation, offline source checks, incomplete archives and changed provider interfaces |
| `test-rust` | Core and alloc, C and C++ ABI, TLS, recursion, unwind, process creation, dynamic loading, confinement, networking, Mio, Tokio, Hyper, Rayon and ripgrep |
| `test-cargo-http2` | Use a private TLS sparse registry served by Node.js. Verify HTTP/2 requests, fetch a fixture crate as an ordinary user and run `cargo run --frozen` from the cache. |
| `test-rust-native` | Compiler, Cargo, macros, build scripts, formatter, Clippy, rustdoc and SDK on an extracted package image. Rebuild and run ripgrep from a portable source export. |
| `test-rust-install` | Real tpkg installation, ownership and the native checks on a fresh GNU root |
| `test-elfx86exts` | Install the application without Rust, check ownership and the manual, then inspect known opcodes, a program and a DSO as an ordinary user. |
| `test-rust-selfhost` | Build rustc and its driver on Tunix using the installed LLVM. Verify driver identity, rebuild the standard library with this compiler, then link and run a threaded ThinLTO program against the private sysroot. |
| `benchmark-rust` | Matched Linux-host and KVM guest workloads with separate thread startup, warm pools, synchronization, process launch and search timings |

Append `-uefi` to a guest test target to use UEFI. The benchmark runs with LTO
and qualified hardware waits. Specify `RUST_VCPU_PINS` and `RUST_HELPERS`
together for a custom placement. Inspect the affinity report, samples and
summary under `build/rust/vm-perf/benchmark/`. Keep builds and other VMs
idle while measuring. The host comparison includes virtualization overhead.
