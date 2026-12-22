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
against the system liblz4.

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
runs passed after the final fault-headroom fix.

A subsequent final smoke also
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

## Transparent page policy

`make -j32 benchmark-vm` rotates six combinations of large faults, small
folios, background promotion and explicit hints. A second pass measures
lateness against 1 kHz absolute deadlines with two competing workers
touching and discarding 32 MiB allocations. The guest verifies the data,
fork isolation and sparse allocation behavior before shutdown.

Ryzen 9950X, KVM, 8 GiB guest, MWAITX, two same-LLC vCPUs on host 1 and 2,
production LTO. Two boots with six rotated trials each. Medians cover
128 MiB allocations. The sparse case writes one byte per 2 MiB. Free-page
deltas include kernel metadata.

| Policy | Dense first touch | Dense p99.9 store | Faults including fork | Sparse footprint |
| --- | ---: | ---: | ---: | ---: |
| Disabled | 46.53 ms | 3.1 µs | 32,921 | 64 pages |
| Advice only with explicit HUGEPAGE | 10.30 ms | 111.3 µs | 217 | ~34,864 pages |
| 64 KiB batches only | 14.60 ms | 7.4 µs | 2,216 | 64 pages |
| Automatic, both sizes | 10.39 ms | 109.0 µs | 263 | 64 pages |
| 64 KiB with deferred promotion | 14.91 ms | 7.3 µs | 2,216 | 64 pages |
| Large faults only | 10.71 ms | 109.0 µs | 728 | 64 pages |

During the [folio registration](vm-pages.md#ownership-during-a-large-fault)
comparison, automatic first touch took 13.07 ms with individual timestamps,
identity reservations and index lookups. Retaining references and batching
preparation reduced this to 11.13 ms. Grouping publication by index shard
reduced it further to 10.34 and 10.42 ms in successive boots. Each comparison
uses six dense fills per boot.

Keep automatic eligibility with sequential detection, 64 KiB batches,
2 MiB faults, deferred compaction and pressure shrinking. Explicit hints can
overcommit physical bytes on sparse access. For latency-sensitive regions,
use `MADV_NOHUGEPAGE` or test `vm.thp.pmd_fault=0` system-wide.

| 1 kHz wake, six trials | Median trial p99 | Missed ticks in 4,500 samples | Median MiB processed per trial |
| --- | ---: | ---: | ---: |
| Disabled | 26.2 µs | 0 | 3,920 |
| Small only | 33.2 µs | 0 | 10,720 |
| Automatic | 58.0 µs | 0 | 13,968 |

Dense faults increase wake latency under load. Use the small-only mode
for comparison when evaluating a new latency-sensitive workload.

### Application checks

Application and desktop comparisons below used the initial automatic
policy before the descriptor batching optimization. At two workers, three
trials of the same packaged binaries gave these medians. Repeat with
`APP_BENCH_THP=0` and keep the software checks and host placement identical.

```sh
make -j32 benchmark-apps APP_BENCH_PORTS="c-ray 7zip stockfish" \
  APP_BENCH_WORKERS=2 APP_BENCH_THP=2
```

| Application | Disabled | Automatic |
| --- | ---: | ---: |
| C-Ray 3840 × 2160, ms | 449 | 446 |
| 7-Zip compression, KiB/s | 22,618 | 23,570 |
| 7-Zip decompression, KiB/s | 149,117 | 148,990 |
| Stockfish nodes/s | 3,300,254 | 3,389,007 |

The biggest gain is in memory allocation. Application changes here are
small. The wake sample is too short to infer a hard bound or predict
frame latency on a physical display.

### Visible desktop latency

Run `benchmark-wayland-w9` with `TVVT_W9_LOADS="idle cpu io"` and
`TVVT_W9_TUNING=vm.thp.enabled=0`, then repeat with 2. These values use
Quickshell and the EGL renderer. Each cell is the median / p95 of 150
key-to-visible-patch samples in milliseconds.

| Client and load | Disabled | Automatic |
| --- | ---: | ---: |
| GUI, idle | 17.84 / 31.32 | 16.10 / 29.95 |
| GUI, CPU | 17.15 / 31.29 | 18.23 / 31.77 |
| GUI, I/O | 17.65 / 31.23 | 16.06 / 29.94 |
| Terminal, idle | 15.10 / 29.75 | 15.00 / 29.75 |
| Terminal, CPU | 18.95 / 32.68 | 19.19 / 32.84 |
| Terminal, I/O | 15.13 / 29.74 | 15.34 / 29.83 |

The RFB refresh control is about 30 ms. This checks for large
responsiveness regressions. Small changes are within the variation of
the virtual display. The Geany replay also passed during a parallel build.

### File and network checks

The same pinned 8 GiB profile used an ext4 volume on emulated NVMe.
`benchmark-storage` checked the files after shutdown. The HTTP fixture
served a 64 MiB file over QEMU NAT, checked a DNS request, a chunked
response and a truncated transfer, then verified the persistent disk
and ran `e2fsck`. Both boots used the same kernel. These fixtures use
link-time addresses for diagnostic counters, so KASLR was disabled.

| Operation | Disabled | Automatic |
| --- | ---: | ---: |
| 160 MiB write and sync, second file | 40.78 ms | 42.73 ms |
| Remove first 160 MiB file | 2.82 ms | 4.15 ms |
| HTTP discard, two transfers | 337 / 259 ms | 323 / 244 ms |
| HTTP direct writes, two transfers | 267 / 350 ms | 271 / 326 ms |
| HTTP 64 KiB buffered writes, two transfers | 339 / 252 ms | 351 / 250 ms |

These short runs check end-to-end behavior. They are too variable for
a throughput ranking. Use the [storage benchmark](storage-benchmark.md)
for sustained I/O and repeat transfers on the intended network device.

### Host backing and zero-fill

`HOST_THP=off` starts only the emulator with Linux transparent huge pages
disabled. `benchmark-vm` and [the multiprocess comparisons](platform-qualification.md)
record the host policy, the process flag and a whole-emulator memory
snapshot in `*.affinity.json` after timing. These figures include QEMU's
own allocations. The off profile requires `THP_enabled=0` and zero anonymous
huge-page bytes. No global host setting changes.

| Work on the same 8 GiB guest | Host inherits `always`, guest off / automatic | Host off, guest off / automatic |
| --- | ---: | ---: |
| Dense 128 MiB | 46.53 / 10.39 ms | 51.58 / 10.75 ms |
| 16 MiB writable BSS | 5.51 / 0.90 ms | 6.05 / 0.84 ms |
| 32 fills of a 512 KiB mapping | 5.27 / 1.52 ms | 5.56 / 1.65 ms |

Each boot includes six dense and five zero-fill trials. The inherited
profile covers two boots, the host-off control one. Medians exclude
discard and verification. Automatic placement used seven 2 MiB leaves
in BSS and 224 small folios across the medium fills. A kernel test faults
a zero-filled tail before its adjacent, partly file-backed page and
checks both after demotion.

With host THP off, the automatic guest missed one 1 kHz tick in 2,250
samples. Median trial p99 was 61.1 µs versus 21.3 µs with guest THP off.

### Fragmented physical memory

`make -j32 benchmark-vm-fragment` retains a marked page in each free 2 MiB
extent until no complete extent is left. Each trial faults 48 spans in
bursts of eight and finishes writing every page. The 1 GiB pressure guest
checks the original markers and new data after migration. Fill time excludes
verification and the 20 ms between bursts.

| Automatic faults, three rotated trials | First page p50 / p95 | 2 MiB / smaller batch starts | 96 MiB fill |
| --- | ---: | ---: | ---: |
| No compaction, base-page fallback | 1.65 / 1.90 µs | 0 / 0 | 31.86 ms |
| No compaction, 64 KiB fallback | 4.93 / 5.39 µs | 0 / 48 | 8.59 ms |
| Deferred compaction, 64 KiB fallback | 5.22 / 104.13 µs | 5 / 43 | 8.18 ms |
| Synchronous on every miss, 64 KiB fallback | 107.28 / 123.40 µs | 47 / 1 | 5.50 ms |

Each column reports the median across trials. With deferred work, a later
fault can use a whole extent prepared during the pause, explaining its
higher p95. Keep deferred compaction for general use. Synchronous migration
on advice (`vm.thp.defrag=2`) reached 48 large starts and a 5.48 ms fill
when the application explicitly requested large pages. The same setting
made no migration attempts on unadvised faults.

### Mapping relocation

The production `benchmark-vm` guest also doubles a populated 128 MiB
reservation at a specified new address. Each of five pairs alternates order.
Both paths start with a reserved destination and verify every moved page and
the zero-filled extension outside the timed interval. The table covers two
boots, ten samples per operation.

| Operation on the 9950X, 2 vCPUs in one LLC, 8 GiB, LTO | Median | Range |
| --- | ---: | ---: |
| Move PTEs and retain original frames | 4.90 ms | 4.09–7.85 ms |
| Replace destination, libc copy, unmap old extent | 19.38 ms | 17.86–19.71 ms |

These are forced moves. In-place extension needs only the topology edit.

### Shared memory

The same guest maps a 128 MiB memfd twice. It touches every page through
the producer, verifies the second alias, then truncates the file to one byte.
Five pairs per boot alternate advice order. Each large-page run installed
all 128 expected PMDs across both mappings.

| Advice | Fill | Verify second alias | Truncate |
| --- | ---: | ---: | ---: |
| `MADV_NOHUGEPAGE` | 55.19 ms | 44.40 ms | 18.55 ms |
| `MADV_HUGEPAGE` | 11.56 ms | 4.08 ms | 14.88 ms |

These ten-sample medians include page faults. The producer and consumer
share a single guest address space. The separate fork test covers cross-process
retirement and regrowth.

### Regular files

`benchmark-vm` rotates three modes across twelve distinct 8 MiB ext4
ranges. Each starts cold in the guest and verifies a page index on disk.
The second pass faults a private alias of those same bytes. The production
guest uses AHCI and the same two-CPU placement as the anonymous tests.

| Policy | Cold read | Second mapping | Guest faults across both |
| --- | ---: | ---: | ---: |
| Base frames, sequential advice | 6.14 ms | 371 µs | 256 |
| Aligned batches, sequential advice | 5.90 ms | 396 µs | 256 |
| Aligned batches, `MADV_HUGEPAGE` | 5.42 ms | 153 µs | 8 |

These are medians of eight runs over two boots. Aligned allocation alone
helped the cold read slightly and cost some time on the second mapping.
All advised runs installed eight large translations. The largest gain came from reducing
mapping work on a hot cache. Large file faults default to opt-in since a
sparse reader can pay for a full 2 MiB read on its first access.

The test also checks private COW, `mincore`, shared stores, `msync`,
`fsync`, partial-page truncate and zero-filled regrowth. A separate
`test-cache-scale` run exercises a 1 GiB file through reclaim and regrowth.
Both guests shut down cleanly and passed host e2fsck.
