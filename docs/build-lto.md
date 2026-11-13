# GCC full LTO and build profiles

Tunix supports full GCC link-time optimization independently in userspace and
kernel C/C++. It extends the ordinary `-O2` optimization across source files;
assembly remains machine code. It does not merge service processes or optimize
through IPC or a dynamically loaded DSO boundary. Runtime IFUNC/optional-ISA
selection and CET remain in effect.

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
Generic pre-CPUID admission, explicit SIMD crypto and SIMD/state-test files remain
outside this domain. Link-time GPR/ABI flags match the participating units.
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

On the Ryzen 9950X with GCC 15.2, KVM qualification passed native process/loader/
CET/IFUNC tests, required MWAITX/AUTO/masked fallback, UEFI service execution,
CPU-baseline rejection, BusyBox/Bash, writable ext2 roots, all eight Intel/AMD
NIC/IOMMU profiles, Linux/FreeBSD TCP peers and BIOS/UEFI USB shells. The default
non-LTO development profile also passed. An automatic LTO service benchmark
recorded both modes enabled, verified affinity and qualified MWAITX; this does
not establish a speedup over a matched non-LTO baseline. Actual `make demo`
reached the ext2 BusyBox shell and clean reboot preparation with both modes on.
These are virtual results, not physical N100 qualification.

See [GCC LTO options](https://gcc.gnu.org/onlinedocs/gcc/Optimize-Options.html)
for linker-plugin, mixed-object and jobserver semantics.


For exported C SDK clients, static libc's internal LTO is resolved into native
code before archiving. This keeps its ABI available to calls created late by
hosted application optimization. It retains internal library LTO while defining
an explicit runtime/client boundary, as with shared libc. Native services keep
their existing build path. See [SDK contracts and static-runtime tests](ports.md).
