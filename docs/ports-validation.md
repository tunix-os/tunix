# Ports and SDK qualification {#ports_validation}

## November 12, 2026: AMD host, KVM

Wave 1 was qualified on the Ryzen 9950X with the maintained QEMU fork. Guest
tests ran sequentially. These are functional results, not storage/network speed
measurements or physical Intel N100 qualification.

| Coverage | Result |
| --- | --- |
| Full host `make test` suite | Passed |
| Relocated SDK, target identity and compiler-version refusal | Passed |
| Native libraries, host-path rejection, partial links and isolated pkg-config | Passed |
| Ordered patches, archive hashes, source preservation and dependency/staging caches | Passed |
| Shared libc, plugin constructors/TLS, pthreads, IFUNC, fork/exec and dlclose | BIOS/UEFI passed, with LTO off and with user/kernel LTO on |
| Packaged reduced Bash through configure/build/staging | Executed successfully from the ext2 root |
| Existing Bash and SDK-built static BusyBox | PS/2 shell, editing, jobs and exit passed |
| Services | Required MWAITX, AUTO and masked fallback passed |
| Protected multiple NICs | Intel/AMD IOMMUs, BIOS/UEFI, one/two engines: all eight passed |
| USB BusyBox shell | Intel/AMD IOMMUs, BIOS/UEFI: all four passed |
| Root-image assembly | Package overlay and complete recovery inventory verified in ext2 |
| Root-image metadata | Modes, root ownership and paths containing spaces verified |
| Doxygen | Developer-guide hierarchy checked; no warnings |

Required MWAITX recorded nonzero worker and dispatcher hardware attempts with
zero PAUSE fallback. Masked AUTO recorded zero hardware attempts and successful
fallback. This does not replace native WAITPKG qualification on the N100.

Reproduce SDK and package coverage with:

```
make -j32 test
make -j32 test-sdk-tools
make -j32 port-test PORT=bash
make -j32 test-sdk-uefi
make -j32 test-sdk BUILD_DIR=build/sdk-lto USER_LTO=1 KERNEL_LTO=1
make -j32 test-sdk-uefi BUILD_DIR=build/sdk-lto USER_LTO=1 KERNEL_LTO=1
```

Use the host's qualified service backend and profile settings from AGENTS.md for
service execution. Relevant logs use the `build/wave1-*` prefix; generated guest
serial, filesystem checks, flags and hardware records live under
`build/ports-vm`, `build/wave1-lto/ports-vm`, and existing device test directories.
Disposable raw disk copies are not required to repeat the tests.

Wave 1 qualified one runtime per process. Subsequent demand-image mapping
qualification is recorded below; it replaces the anonymous DSO staging limitation.

## Demand-paged runtime qualification

Wave 2's first step replaced anonymous DSO staging with immutable-source mappings.
The Ryzen 9950X/KVM results below cover this implementation, with guest tests run
sequentially:

| Coverage | Result |
| --- | --- |
| Shared ELF geometry parser and full host suite | Passed under the existing sanitizer profiles |
| Independent address-space PFN equality | Passed; clean canonical pages physically share |
| Private COW, mprotect restore, BSS and partial-page zeroing | Passed |
| Source splits, fork, namespace detach and deferred lease retirement | Passed |
| Atomic image-region allocation rollback and unavailable-source fault classification | Passed |
| Shared-libc startup, IFUNC, constructors, pthread/dynamic TLS, repeated exec and dlclose | BIOS/UEFI passed with LTO off and on |
| Metadata mapping ceiling, FD rights/closure and mapped-inode ETXTBSY | Passed in the native SDK fixture |
| Secure/privileged disk exec | BIOS/UEFI passed |
| Services | Required MWAITX, AUTO and masked fallback passed |
| USB shell | Intel/AMD IOMMUs, BIOS/UEFI: all four passed |
| Multiple protected NICs | Intel/AMD IOMMUs, BIOS/UEFI, one/two engines: all eight passed |

The SDK fixture opens a plugin with 1 MiB of readonly data and 128 KiB of BSS,
touches two distant pages of each, and checks independent child data after exec.
An eight-exec LTO run recorded 413 cache-backed image fills and 272 private image
fills across all participating images/helpers. These are event totals, not unique
RAM measurements. Kernel tests compare actual PFNs to establish sharing instead
of summing process RSS.

### Startup comparison

The separate `sdk-launch` fixture times fork/exec through the child's ready byte,
including dynamic startup and opening that sparse-use plugin. It keeps the parent
module live between launches. Two 32-launch runs per implementation gave:

| Implementation | Mean per launch, run 1 | Run 2 |
| --- | --- | --- |
| Retained qualified Wave 1 runtime/kernel | 2.489 ms | 2.538 ms |
| Demand-paged runtime/kernel | 1.533 ms | 1.533 ms |

The combined mean fell by 39%. Both used user/kernel full LTO, identical benchmark
executable/plugin hashes, matching compiler/build flags, two KVM vCPUs on host
CPUs 1/2, and helpers on 0/8/16/24. Affinity was checked before/after measurement.
Runs alternated before/after, with no concurrent VM/build. This is a warm,
small-program startup comparison on this AMD host, not a universal application
speedup or physical Intel N100 qualification. Pinning cannot exclude unrelated
host work.

Reproduce the current fixture after `make test-sdk` with:

```
python3 tools/ahci_test.py --profile root --shell --shell-kind busybox \
  --one-disk --sdk-benchmark --root-source build/ports-vm/sdk-root.img \
  --executables build/ports-vm/userspace --disk build/ports-vm/images/tunix.img \
  --output build/sdk-startup --vcpu-pins 1,2 --helper-cpus 0,8,16,24
```

Select pins for the actual host. For performance, build once with explicit
`USER_LTO=1 KERNEL_LTO=1`, retain the corresponding paths, then run sequentially
without builds. The comparison's hashes, flags, per-run timings and affinity
reports are retained under `build/wave2-step1-bench`; validation logs use
`build/wave2-step1-*`. Disposable filesystem copies are not required evidence.

See [runtime image contracts](runtime-loader.md#demand-paged-images) for lease,
quota and cache limits. This initial qualification preceded executable-page
reclaim; the subsequent reclaim qualification below supersedes that residency
limitation. Swap remains unimplemented.

## Executable-page reclaim qualification

On November 12, 2026, sequential Ryzen 9950X/KVM tests qualified common
file/image reverse mappings and clean-image eviction/refault:

| Coverage | Result |
| --- | --- |
| Full host suite and Doxygen | Passed; no documentation warnings |
| 300 independent spaces and allocation-failure rollback | Passed; retirement allocates no VM metadata |
| Accessed-bit aging, disabled policy, PROT_NONE and marker refault | Passed |
| Private COW preservation, inherited markers and temporary futex pins | Passed |
| Prepared-fault races with reclaim and unmap/remap | Passed |
| Live plugin execution during repeated sweeps, fork and loader activity | BIOS/UEFI passed, with LTO off and on |
| Secure disk execution | Intel/AMD IOMMUs, BIOS/UEFI passed |
| Services | Required MWAITX, AUTO and masked fallback passed |
| Existing writable filesystems | FAT32 and indexed ext2/NVMe with 1/2/4-KiB blocks passed |
| USB shell | Intel/AMD IOMMUs, BIOS/UEFI: all four passed |
| Multiple protected NICs | Intel/AMD IOMMUs, BIOS/UEFI, one/two engines: all eight passed |

The native `sdk-reclaim` fixture runs two plugin callers alongside eight forced
cache sweeps, eight forks and repeated loader opens/closes. It checks unchanged
shared readonly bytes, independent private BSS and fresh state after quiescent
unload/reload. Both eviction and refault counters must advance. Kernel tests
separately control fault preparation/publication races and compare physical
ownership; sweep counts alone do not establish freed RAM or bounded latency.

Reproduce the focused coverage with `make test-disk-exec`, `make test-sdk` and
`make test-sdk-uefi`. Explicit `BUILD_DIR=build/image-reclaim-lto USER_LTO=1
KERNEL_LTO=1` selects the separately qualified LTO profile. Use the service and
device matrix settings above for broad regressions. Concise logs/results use
`build/image-reclaim-*`; disposable raw filesystem copies are not required.
These KVM results do not replace native Intel/N100 qualification.

### Reclaim bookkeeping cost

Two alternating 32-launch runs compared the retained demand-paged build from
commit `4afe461` with executable-page reclaim enabled:

| Implementation | Mean per launch, run 1 | Run 2 |
| --- | --- | --- |
| Demand paging before reclaim | 1.530 ms | 1.547 ms |
| Common reverse mappings and image reclaim | 1.548 ms | 1.593 ms |

The combined mean increased from 1.538 to 1.571 ms (2.1%) in this small warm-start
fixture. Both used full user/kernel LTO, identical benchmark executable/plugin
hashes and matching compiler flags, with two KVM vCPUs on CPUs 1/2 and helpers on
0/8/16/24. Runs were sequential with no concurrent builds; affinity was verified
around each timed section. This measures ordinary startup bookkeeping, not
reclaim throughput or behavior under arbitrary memory pressure. The live sweep
and deterministic kernel tests establish correctness during pressure separately.
Hashes, flags, timings and affinity reports are under `build/image-reclaim-bench`.
