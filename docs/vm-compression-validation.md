# Compressed paging qualification {#vm_compression_validation}

Qualified 2026-11-12 on the Ryzen 9950X/KVM and AZW Intel N100. The implementation
is enabled by default. [Owned pages and residency](vm-pages.md) describes the
contracts; [runtime tuning](runtime-tuning.md) lists controls and counter units.
Disk swap and alternative codecs are future work.

## Functional coverage

The sequential 18-profile matrix passed host tests/Doxygen, store TSAN, native
userspace, required MWAITX/AUTO/masked service execution, BIOS/UEFI SDK execution,
low-memory pressure, BIOS/UEFI shared resize, Intel/AMD ext2 writes, Intel/AMD USB
shells, process queries, full-LTO pressure and full-LTO UEFI SDK execution. The
host codec/store tests use ASan/UBSan and compare both encode/decode directions
against the system liblz4. Doxygen completed without warnings.

Bootstrap VM tests exercise alias-allocation failure, exact reversible-page
recovery, COW and token fork, pins, permissions, failed restoration, concurrent
faults, unmap/remap, shared extent epochs and private-file truncation. A 300-alias
case checks bounded isolation cursors and deferred alias retirement. Architectural
CET page-table splits are accounted separately from reversible allocations.

The real disk-installed `sdk-compression` program runs two hot-reader threads
while repeatedly withdrawing mappings, forks with nonresident contents, changes
child data and verifies the parent's original bytes. It exercises normal CPL3
faults and libc, rather than an internal-only restoration path.

`test-compression-pressure` fills and verifies a 300-MiB working set in a 256-MiB
VM: fifteen pages per sixteen have LZ4-friendly patterns; the remaining pages
contain pseudorandom, poorly compressible data. It checks process v4 paged-byte
accounting and positive net pool savings, then disables new pool admission and
verifies child OOM/SIGKILL, wait and parent recovery. Twenty consecutive full-LTO
runs passed after the final fault-headroom fix. A subsequent final smoke also
passed; these unpinned runs are functional evidence, not latency benchmarks.
The CPU-scaled pager passed on the 9950X with both two and twelve KVM vCPUs.
The fixture checks that the worker ceiling equals the online CPU count and
starts one reader per vCPU, verifying disjoint parts of the full working set
concurrently. The same runs verify the pool-disabled OOM recovery.

Useful reproduction commands, run VM targets sequentially:

```sh
make -j32 test docs
make -j32 test-compression-tsan
make -j32 test-userspace USER_TEST_CPU_PM=1
make -j2 test-service-execution SERVICE_TEST_WAIT=mwaitx USER_TEST_CPU_PM=1
make -j2 test-service-execution SERVICE_TEST_WAIT=auto USER_TEST_CPU_PM=1
make -j2 test-service-execution SERVICE_TEST_WAIT=auto \
    USER_TEST_CPU=host,-mwaitx,-waitpkg USER_TEST_CPU_PM=0
make -j32 test-sdk
make -j32 test-sdk-uefi
make -j32 test-compression-pressure
make -j32 test-compression-pressure COMPRESSION_TEST_CPUS=12
make -j32 test-compression-pressure BUILD_DIR=build/compression-lto \
    USER_LTO=1 KERNEL_LTO=1
```

Use WAITPKG and the documented CPU-PM settings for Intel required-service runs;
do not substitute MWAITX exposure or a CPUID bit for actual helper qualification.

## Matched startup measurements

Three sequential samples per configuration used the 9950X, two KVM vCPUs pinned
to host CPUs 1/2, helpers on 0/8/16/24, 1 GiB guest RAM and GCC full LTO for both
kernel and userspace. Each sample measured 32 fork/exec operations with the same
SDK launch/leaf/plugin fixture. All runs selected validated common TSC; reports
recorded affinity at measurement start/end and artifact/build identities. No
build or second VM ran concurrently with measurement.

| Configuration | Median per operation | Sample range |
| --- | ---: | ---: |
| Previous owned-image-reclaim baseline, `b1db33e` | 1.522 ms | 1.501–1.550 ms |
| New owned-page registry/pager, compression enabled | 1.572 ms | 1.563–1.590 ms |
| Same new build, automatic compression disabled | 1.594 ms | 1.580–1.610 ms |

The enabled build was 3.28% slower than the previous baseline. Enabling versus
disabling automatic work differed by 1.40%, with overlapping sample ranges;
this small sample does not establish an enabled-mode speedup or zero overhead.
The comparison measures startup without memory pressure, not compression
throughput or a general application workload. Stable descriptors and residency
bookkeeping remain in use when automatic compression is disabled.

## Native N100

The four-core, 16-GiB N100 booted the full-LTO installed ext2-root profile with
both VT-d units active, USB input and `rtl8169-drv`. EFI payload SHA-256:
`44d0568864dc5abc955e2d6b3e6adebe521ef6c73ef9c6595dbdd6a75fa95efa`.

The SDK test passed with 227 page-outs, 53 restores and 15791 hot-reader passes.
A later snapshot reported 66 restores, zero restore failures, four reserve frames
and 144 KiB net savings (640 KiB logical contents, 496 KiB charged pool RAM).
`top` displayed per-process PAGED-KiB for live services. This forced sweep may
compress their ordinary pageable data; their resident transport buffers remain
excluded. USB keyboard input and a 1616528-byte HTTP download remained functional;
Linux verified the downloaded runtime's SHA-256 after clean ACPI reboot.

Disk-backed SDK, `top`, sysctl and the newly created kernel log were retrieved
from Linux. The current log contained no error/panic tags, and offline ext2
checking passed. Screenshots were transcribed and removed. Linux stayed the
default boot target. The temporary SDK fixture/runtime and test logs are removed
after readback; they are not part of the normal native installation.

Common-TSC admission refused this boot and selected ACPI-PM, as in prior N100
network runs. This is paging/driver/storage functionality coverage with clock
fallback, not new required-WAITPKG timing evidence. The 16-GiB hardware run used
forced sweeps over a 4-MiB fixture; actual sustained low-memory qualification is
the separate 256-MiB KVM test, not a claim about N100 memory-pressure performance.

## Evidence and limits

Local artifacts are under `build/compression-c6/`, `build/compression-bench/` and
`build/compression-native/`. Those ignored paths hold build-specific logs and
provenance, not source dependencies. The normal test targets reproduce the
important contracts on another machine.

Compression cannot guarantee a useful ratio. Wired memory, full pools and
incompressible contents can still exhaust RAM. The current OOM policy kills the
faulting process; it does not rank global victims. There is no disk backing,
hibernate image, Zstd recompression or SIMD kernel codec path. These are optional
extensions rather than incomplete compressed-page ownership contracts.
