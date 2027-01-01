# GCC full LTO and build profiles

Full link-time optimization (LTO) lets the compiler optimize across source files
within a final link. Profile-guided optimization (PGO) additionally tells it
which paths run often. Both preserve the target CPU baseline, CET and runtime
IFUNC dispatch. Separate processes and shared libraries keep their ABI boundaries.

## Selection

`USER_LTO` and `KERNEL_LTO` accept `auto` (default), `0`, or `1`:

| Invocation/profile | Automatic userspace/kernel LTO |
| --- | --- |
| Ordinary development, self-tests or scheduler debugging | Off |
| `make debug` / `make debug-uefi` | Off |
| `make demo` | On |
| `PERF_TESTS=1 SELF_TESTS=0 SCHED_DEBUG=0` | On |
| Native storage and shared-resize benchmarks (without the general PERF_TESTS payload) | On |

Explicit switches override the automatic choice, including for qualification:

```sh
make -j32 test-userspace USER_LTO=1 KERNEL_LTO=1 USER_TEST_CPU_PM=1
make demo USER_LTO=0 KERNEL_LTO=1
make benchmark-service USER_LTO=0 KERNEL_LTO=0
make lto-info PERF_TESTS=1 SELF_TESTS=0 SCHED_DEBUG=0
```

`lto-info` reports the current invocation. Demo's recursive production build sets
`LTO_DEFAULT=1`; it preserves explicit switch overrides. Debug information (`-g`)
is retained in both modes: symbols are useful for postmortem analysis even though
LTO makes source-level stepping less direct. Flag stamps invalidate objects when
the effective mode changes. Clean builds are not needed to switch modes. GCC IR is compiler-version-specific;
clean the build directory after a compiler upgrade. Service image hashes change with
code generation; refresh persistent-root service binaries with the matching kernel.
Demo already regenerates its root from the current binaries.

## Package policy

`make -j32 ports-optimization` prints one JSON record per source package for
the selected SDK. Use `PORT=firefox-esr` or `PORTS="mesa qt6-base quickshell"`
to narrow the report. Like `ports-plan`, it reads the existing demo SDK unless
you select a workspace. This describes the requested build. A particular
archive's `+MANIFEST.json` records its producer and, for new builds, its
`optimization` settings.

| Producer | Production behavior |
| --- | --- |
| C SDK | GCC full LTO with compiler-aware archive tools. The SDK resolves its internal libc LTO before export. |
| GNU cross C/C++ | The target compiler, archiver, symbol reader and ranlib use the same GCC toolchain. Host generators stay separate. |
| Cargo applications | Rust fat LTO. Native C components also retain machine code for consumers outside the GCC link. |
| [Firefox ESR](firefox.md) | Clang ThinLTO with scoped virtual-call CFI. The optional GCC variant uses full LTO. Rust, assembly and WASI retain their own build rules. |
| [Clang and LLVM 23](native-toolchain.md#clang-and-llvm) | The compiler itself is built without LTO. Its development archives contain native objects for both GNU and LLVM linkers. Programs compiled with Clang can use ThinLTO. |
| Saved GCC, Rust (including its LLVM) and other native products | Reuse the producer's release build. Changing SDK LTO never retrofits a compiler or initiates a bootstrap. |
| Data | No target compilation policy. Some Meson ports also use a target compiler solely for configuration probes. |

The default target level is `-O2`. A [recipe](ports.md#recipes-and-sources)
can request `"optimization": {"level": 3}`. An LTO exception requires
`"lto": "off"` and a nonempty `reason`. Neither setting can enable LTO
in a non-LTO SDK. Training never selects `-march=native`.

Use `make -j32 test-optimization-toolchain RUST_GUEST_JOBS=24` on a 24-vCPU
test host to exercise the installed compilers. Adjust the job count to the
available CPUs. The test requires saved packages. An ordinary account builds
a slim C LTO archive, links it with C++, trains the program and checks another
input after the feedback build. It also builds a Rust fat-LTO executable and
verifies shadow stack properties on each final link.

### Training a package

Training is an explicit maintainer task. The guest runs an instrumented target
on a disposable disk under KVM. It needs the production SDK, a matching Tunix
GCC cross toolchain with libgcov and gcov-tool, and the normal source-build
prerequisites. Graphical workloads also need the EGL test environment.
Keep timing runs separate from other builds and guests.

| Step | Command for SQLite |
| --- | --- |
| Build the instrumented program and run its workload | `make -j32 port-train PORT=sqlite` |
| Produce clean trial archives with feedback | `make -j32 port-sample PORT=sqlite` |
| Compare the CLI and library against plain LTO on different queries | `make -j32 benchmark-pgo-sqlite` |
| Inspect trial selection | `make -j32 ports-plan PORT=sqlite TPKG_PGO=sqlite TPKG_BINARY_ONLY=1` |
| After qualification, select the trial in the local binary cache | `make -j32 port-promote PORT=sqlite` |
| Return this producer to ordinary LTO without deleting archives | `make -j32 port-unpin PORT=sqlite` |

The default training workspace is `build/optimization`. To use another,
pass the same `BUILD_DIR` to the maintenance commands. When testing in a
different build tree, point `TPKG_PROFILE_DIR` at the training workspace's
`feedback` directory. Raw counter reuse requires the original workspace
because GCC checks generated source locations. Finished archives follow
the usual [tpkg compatibility rules](tpkg.md).

| `TPKG_PGO` | Selection in a production build |
| --- | --- |
| `auto` (default) | Prefer a compatible approved binary. If it is unavailable, ordinary staging tries the unprofiled LTO package before considering a build. |
| `0` | Ignore all profiles, including approved ones. |
| `mesa,quickshell` | Select these private trials. Other packages keep automatic selection. Source and primary binary names are interchangeable. |

No mode launches training during staging, boot or `make demo`. Use
`TPKG_BINARY_ONLY=1` to require archived binaries, including when restaging
a trial with `port-sample`. Promotion never rebuilds packages. A package
lock fixes the selected artifacts independently of later promotion.

### Workloads and validity

Declare `"pgo": {"training": "sqlite", "revision": 1}` inside
`optimization`. The name selects a reviewed directory under
`tests/optimization/` containing `run.sh` and optional `guest.json`.
The fixture can add runtime packages, request a graphical seat, or link a
separate `client.c` against a static archive. A workload edit changes the
profile identity without invalidating unprofiled packages.

| Boundary | What is checked |
| --- | --- |
| Generate | Only the selected producer is instrumented. It never enters the package cache. An interrupted guest run can reuse the private build. |
| Collect | Require successful workload exit, orderly shutdown and an independent filesystem check. Merge per-process files by common compilation unit. |
| Rebuild | Match source, target, features, compiler, headers, dependency payloads and counter contents. Check that GCC opened every collected profile. Code the workload did not exercise keeps normal optimization. |
| Promote | Verify the tested archive and all split outputs. Publish the immutable record and counters before switching the local selection. |

An exact build applies the same preference, requiring exact provenance for
either archive. Only an explicit trial rebuild consumes raw counters. If
those counters are stale or absent, retrain or use `TPKG_PGO=0`. Binary
selection reads the pin without scanning counters.
Keep prebuilt archives, saved toolchains and active profiles when reclaiming
space. Successful training discards its instrumented tree unless
`TPKG_KEEP_WORK=1`.

### Comparing trials

Build both packages before timing. Run the control with `TPKG_PGO=0`, then
select the trial with `TPKG_PGO=<port>`. Use `TPKG_BINARY_ONLY=1` for both
runs. Keep the CPU placement, guest resources, renderer and firmware identical.
Alternate the order when repeating a comparison. Retain each run's raw
results separately because the benchmark targets reuse their output paths.

| Producer | Training workload | Independent checks |
| --- | --- | --- |
| [Firefox ESR](firefox.md#trial-builds-with-compiler-feedback) | GCC variant only. Local pages and standalone JavaScript | `test-firefox-desktop`, `benchmark-firefox` with the matching source for Octane |
| Mesa | Qt's Wayland and EGL probes | `benchmark-virgl` for drawing, transfers and synchronization |
| Qt Base and Declarative | Qt runtime, Quick, networking and presentation | `benchmark-tvvt-shell` for panel startup, resource use and input latency |
| Quickshell | The graphical shell probe | `benchmark-launcher` and `benchmark-tvvt-shell` on the desktop |
| SQLite | Indexed reads, updates and transactions | `benchmark-pgo-sqlite` links both static archives and also compares the CLI programs |

Review individual workloads, responsiveness, peak memory and package size
before promotion. A profile for an application does not automatically select
profiles for the libraries that it uses.

`benchmark-pgo-sqlite` uses the private trial when present and otherwise
compares the approved binary with ordinary LTO. It checks that the two
packages actually differ in profile selection before timing. Set
`IOMMU_TEST_VENDOR=amd` or `intel` to choose the virtual IOMMU for the
training VM and the comparison.

### Native runtime and service experiments

`make -j32 benchmark-pgo-libc` tests sorting and filename matching in
private copies of the algorithms. Only these functions receive feedback.
The caller, allocator, clock and installed libc are identical for both
variants. The training VM uses smaller arrays and different patterns.
The timing VM verifies each result and alternates the two variants in
opposite orders after warmup, just like the SQLite comparison. Both tests
write raw times to `samples-ms.json` in their respective `libc-times` and
`sqlite-times` directories under the training workspace.

`make -j32 benchmark-pgo-network` evaluates `network-srv` and
`virtio-net-drv` on a separate image. Set `SERVICE_BENCH_VCPU_CPUS` and
`SERVICE_BENCH_HELPER_CPUS` to valid, disjoint host placements. The private
collector reserves one output descriptor per worker image before capability
mode. Both timed images omit the collector and disable packet capture.
The workload checks HTTP, DNS, file persistence and failed transfers. The
report in `pgo-network/elapsed-ns.json` keeps six 64 MiB transfers per
destination. Successive connections can alternate between fast and slow
paths. The run balances odd and even connections and reports both the
median and the change in total time for equal amounts of data. Compare
discard, file and buffered file separately.

This experiment never installs service profiles. Normal service and driver
builds use the ordinary userspace LTO setting. The kernel, libc, early
runtime and loader receive no PGO instrumentation.

## Link and instruction boundaries

Userspace LTO links run through the GCC driver with `-nostdlib`, preserving each
image's existing PIE/shared/static and native interpreter properties. Shared
libraries use PIC at final code generation, not executable PIE assumptions.
Native archives use `gcc-ar`/`gcc-ranlib`; BusyBox and Bash inherit the same ISA/LTO
policy through their compiler wrapper. No host startup, libc or pthread runtime
is introduced. Function exports, TLS, SHSTK properties and IFUNC relocation
remain part of the native loader contract.

Early libc relocation, the loader bootstrap and memory IFUNC implementations stay
non-LTO. This preserves their early-runtime and target-specific code-generation
boundaries. Other native C/C++ units participate normally; no `-ffast-math`,
blanket ISA upgrade or changed symbol-interposition policy accompanies LTO.

Kernel LTO combines the GPR-only C/C++ domain into a native relocatable
`kernel/lto.o` using `-flinker-output=nolto-rel`. This performs full interprocedural
optimization, then removes IR before ordinary linker-script placement. Public
symbols remain available to separately compiled assembly and other native objects.
CPU admission, explicit SIMD crypto and register-state tests stay outside
this domain. Link-time GPR/ABI flags match the participating units.
`check-gpr` also audits the separate [legacy XMM assembly routines](x86-execution.md#interrupt-and-extended-state-ownership).
The existing boot layout, page permissions and constructor rejection stay intact.

`check-gpr` inspects generated machine code, including the aggregate LTO object
and generic CPU admission. It rejects unresolved `.gnu.lto_*` sections instead of
mistaking an empty IR disassembly for successful validation. LTO kernel links run
this audit before an image can use the ELF. Fewer audited object files reflect
aggregation, not fewer source files checked.

GCC link workers share GNU Make's jobserver. Compiler wrappers preserve inherited
jobserver descriptors; standalone links use one worker rather than independently
spawning a full host's worth of processes. Upstream port builds keep their own
existing bounded make parallelism. LTO increases link work/memory and can change
code size; measure runtime benefits rather than assuming an improvement.

## Qualification

`make test-lto-toolchain` exercises real LTO archives, shared-library TLS/exports,
SHSTK properties and generated-code GPR auditing. It checks automatic modes and
independent overrides. Native process/loader/CET/IFUNC and service execution tests
must also run with both switches explicitly enabled. Exercise required hardware
waits, AUTO and masked fallback, BIOS/UEFI shells, writable roots and device I/O.
Keep an ordinary non-LTO regression profile as well.

The service, network, scheduler, synchronization, IPC and task-scaling runners
capture adjacent build flag stamps and effective LTO settings in their metadata.
Missing stamps are recorded as unknown, not inferred from the image name.
Benchmark results must identify both effective settings. Compare like-for-like
workloads sequentially with verified affinity and no concurrent build/stress;
benchmark instrumentation is distinct from self-tests/scheduler debugging.
Physical qualification remains separate from KVM results.

See [GCC LTO options](https://gcc.gnu.org/onlinedocs/gcc/Optimize-Options.html)
for linker-plugin, mixed-object and jobserver semantics.

For exported C SDK clients, static libc's internal LTO is resolved into native
code before archiving. This keeps its ABI available to calls created late by
hosted application optimization. It retains internal library LTO while defining
an explicit runtime/client boundary, as with shared libc. Native services keep
their existing build path. See [SDK contracts and static-runtime tests](ports.md).
