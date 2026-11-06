# Storage-only measurements

`fsbench NEW_FILE MiB [overwrite|remove|orphan|truncate|read|profile]` creates a fresh file exclusively (1 through 4096 MiB),
writes a deterministic offset-dependent pattern in 64-KiB calls, fsyncs, and
reads/verifies every byte twice. It explicitly synchronizes the parent directory
after namespace changes and the file after truncate, outside the reported
operation timings. It retains the file even on failure for diagnosis.
Existing files are never opened for modification. `profile` adds overwrite,
per-operation user/kernel CPU accounting and a third read without verification
in each phase. See [the 4-GiB investigation](storage-gap.md) for results and controls. `read` opens an existing
pattern file read-only and runs two verification passes without writing. The optional `overwrite`
argument adds a second write/fsync/read cycle to the file this invocation created,
using a different byte pattern. `write_ns` includes pattern generation;
`durable_ns` includes final fsync. `read_verify_ns` includes validation CPU time.
Pass numbers do not assert cold/warm residency. Small cache-resident cases and
files larger than cache must be distinguished when interpreting results.

`make -j32 benchmark-storage IOMMU_TEST_VENDOR=amd` uses disposable ext2 root
images, two sequential 8-MiB files, three paired read-only runs on those files,
a 2-MiB create/overwrite case, two concurrent
2-MiB files, exact offline readback and e2fsck. The 9950X
fixture pins vCPUs 1/2 and helpers 0/8/16/24; it is not portable to the N100's CPU
numbering. Run without concurrent builds/stress or other performance VMs. Override
`STORAGE_BENCH_OUTPUT` to preserve each result. `STORAGE_BENCH_TRANSPORT=nvme`
selects NVMe and passes the matching root-transport selection to the image build.
`STORAGE_BENCH_LARGE=160` adds a 160-MiB file and expands the disposable
root image, exercising allocation beyond one ext2 block group and the cache
budget. Compare its timings separately from the default 128-MiB image.
Serial, launch commands, affinity verification, image hashes and offline checks
remain under the output directory. No external network or host block device is
used by fsbench.

`cache::counters()` exposes monotonic hit/miss/fill/fill-error, page-write,
durability-fence, reclaim and admission-pressure counters to kernel diagnostics.
Samples are relaxed and require quiescent boundaries for exact deltas; these are
cache callbacks, not hardware command counts or a stable userspace ABI.
`ext2::Mutator::diagnostics()` reports allocation groups/bits examined, attempted staged
metadata/data page writes and edit fences under the existing mutation serialization.
The counters distinguish repeated allocation scans from actual device latency.
The fixture snapshots cache counters through read-only QTest accesses with the
vCPUs stopped before/after the command sequence. It resolves the matching kernel
ELF symbol, rejects layout drift, and records `.cache.json` deltas. Counts include
shell/executable and background cache activity within that interval, not only the
benchmark's file bytes. No production syscall or counter-reset authority is added.
Ext2 allocation diagnostics still require kernel instrumentation/debugger access.

V0 is a baseline rather than a complete workload suite: controlled cold-cache
reads, random I/O, explicit latency histograms and
fault-matrix expansion remain necessary as the corresponding VM features land.
No throughput claim may omit the final fence or compare differing QEMU host-cache
policies. Host fsbench tests qualify patterns and refusal behavior, not storage
performance. Generic cache ownership tests execute against production code in
kernel self-test boots.

Initial AHCI V0 samples (9950X, two pinned vCPUs, 8-MiB fresh files): durable
writes took 610.1 and 611.3 ms; read/verify passes took 79.6--81.7 ms. The working
set exceeded the 512-KiB baseline cache. Raw evidence: `build/storage-v0/` and
`build/storage-v0.log`. These include pattern generation/validation and are not
bare device throughput or Linux/FreeBSD comparisons.

The first expanded-cache version regressed AHCI writes to 757--783 ms because
flush acquired the index lock for every descriptor. Batched index scans removed
that regression: repeated 8-MiB writes then took 519--535 ms and reads 66.7--67.2
ms. Evidence: `build/storage-v2-batched-scan/`. Do not attribute this change to
media bandwidth; the cache indexing/scan cost changed as well as its capacity.

NVMe V2 samples took 354--359 ms for durable 8-MiB creates and 46.4--48.9 ms for
read/verify. The 2-MiB cache-fitting case read/verified in 1.7--2.1 ms; its overwrite
phase took 33.0 ms including fsync. Two concurrent 2-MiB files passed exact
readback. Evidence: `build/storage-v2-nvme/`. These virtual AHCI/NVMe results do
not qualify physical storage performance or prove scalability beyond this pair.

Final expanded AHCI workload with counter snapshots passed exact byte readback,
including concurrent writers and changed-pattern overwrite. The two 8-MiB
creates took 565.8 ms each; whole-workload deltas were 167437 cache hits, 15041
fills, 34788 page-write attempts and 6309 fence attempts, with no fill errors or
admission pressure (`build/storage-v2-observed/`). This also shows why V3--V5
remain important: the new cache has not eliminated per-edit write/fence traffic.

Validation at the V2 checkpoint: full host suite; dynamic cache boot tests;
required MWAITX with actual helper attempts and no PAUSE fallback, AUTO and
masked PAUSE service profiles; ext2 UEFI/VT-d and FAT32 BIOS/AMD-Vi write/readback
regressions; pinned AHCI/NVMe filesystem benchmarks. The observer's host test
checks layout refusal, read-only commands and unconditional VM resume. Logs use
`build/vm-v2-*` and `build/storage-v2-*` prefixes. These are emulator functional
and diagnostic results, not new bare-metal qualification.

## V3/V4 qualification

The final two-vCPU, pinned 9950X samples are in `build/storage-v34-ahci-final/`
and `build/storage-v34-nvme-final/`, including serial, command/image hashes,
affinity and counter snapshots. Tests ran sequentially without concurrent builds
or stress. Timings still include pattern generation/verification and final fsync.

| 8-MiB fresh-file sample | AHCI | NVMe |
| --- | --- | --- |
| Write plus fsync | 469.7--473.9 ms | 333.6--334.8 ms |
| Read/verify passes | 20.2--41.6 ms | 20.5--33.4 ms |
| Whole-workload fills / backend read attempts | 15142 / 7658 | 15129 / 9242 |
| Whole-workload dirty page writes / backend write attempts | 34788 / 23505 | 34788 / 23505 |

Both transports passed changed-pattern overwrite, concurrent files, exact offline
byte checks and e2fsck. Whole-workload fence attempts were 6160, with zero cache
fill errors or admission-pressure events. Those counters cover the full fixture,
not just one timed file. They show real request merging; they do not establish
bare-metal throughput, Linux/FreeBSD parity, or scaling beyond two guest CPUs.

The first readahead worker polled and usually arrived after demand reads. An
explicit queue wakeup helped, but overlapping windows still produced redundant
work. Extending a tracked horizon instead of repeatedly enqueueing overlapping
windows reduced AHCI read attempts from 15042 to 7658 in these samples. Pure
policy tests cover nonoverlap, growth, metadata probes, reset and extent bounds.
The intermediate evidence remains under `build/storage-v34-ahci/` and
`build/storage-v34-ahci-wakeup/`; neither is the final implementation.

AHCI fault profiles qualify timeout, I/O/fence failure, IOMMU containment and
reserved 64-KiB merged writeback with ordinary slots full and ordinary staging
denied. NVMe UEFI/VT-d qualifies 64-KiB reserved reads and writes under the same
ordinary-credit pressure, plus injected flush failure. Boot tests cover range
limits, retained newer dirty versions, speculative failure/cancellation,
publication exclusion, reservation pressure and bounded background batches.
The required-MWAITX, AUTO and masked-PAUSE service profiles include their marker.
Ext2 indexed UEFI and FAT32 write fixtures retain independent filesystem checks.

The remaining per-edit fences, read-before-full-page-write cost and inode-aware
readahead/metadata batching belong to later filesystem integration. V3/V4 do not
make ordinary ext2/FAT32 writes asynchronously durable or provide a full
multi-request NVMe cache pipeline.


## V5 qualification

Final samples use the same pinned two-vCPU 9950X fixture and host-cache policy
as V3/V4, run sequentially without concurrent builds or stress. Evidence is in
`build/storage-v5-ahci-final/` and `build/storage-v5-nvme-final/`; each retains
serial, launch/image identity, affinity and cache-counter snapshots.

| 8-MiB fresh-file sample | AHCI | NVMe |
| --- | --- | --- |
| Write plus fsync | 42.1--44.8 ms | 35.6--36.4 ms |
| Read/verify passes | 15.2--20.6 ms | 15.5--17.1 ms |
| Whole-workload fills / backend read attempts | 9551 / 1041 | 9555 / 1388 |
| Whole-workload dirty page writes / backend write attempts | 7939 / 1466 | 7939 / 1466 |

Whole-workload fence attempts fell from 6160 at V3/V4 to 724. Both transports
passed exact persisted bytes and e2fsck, with zero fill errors or admission
pressure. The create timings include all growth fences and final fsync; the
improvement does not rely on returning before new allocations are durable.
Bounded allocation batches, direct initialization, bitmap hints and larger
contiguous reads/writes account for the changed work. These samples are not
Linux/FreeBSD comparisons, latency distributions or physical-media qualification.

Host tests cover all supported ext2 block/inode geometries, real ENOSPC with
unpublished partial allocation, ordering of allocation and privilege removal,
deferred-overwrite errors and retained failure state. FAT32 tests cover mirrored
and active FATs with 512/4096-byte sectors, bounded append/unaligned reads and
explicit/deferred fences. Independent e2fsck/fsck.fat checks remain required.
Live coverage includes indexed ext2 on AHCI/VT-d and NVMe/AMD-Vi, FAT32 on
AHCI/AMD-Vi, synchronous diagnostic mode, and required MWAITX/AUTO/masked-PAUSE
service profiles with the cache-store boot tests. UEFI reboot, power-off and
power-button tests preserve an overwrite issued without fsync and independently
verify the clean ext2 image. Logs use `build/v5-*`.

The separate 288-MiB-image AHCI fixture (`build/storage-v5-large/`) created a
160-MiB file in 924.8 ms including fsync; read/verify took 344.7--388.1 ms.
It crossed allocation groups and cache capacity, passed exact offline readback
and e2fsck, and is not directly comparable to the smaller-image timing samples.

The canonical physical cache remains intentional through V5. Inode ownership,
sub-page alias retirement and file-backed mmap move together in V6; filesystem
I/O serialization, cold-cache controls and wider concurrency tuning remain
explicit limits, not implied by these throughput improvements.

## V6 qualification

`build/storage-v6-qualified-ahci/` and `build/storage-v6-qualified-nvme/`
retain sequential, pinned two-vCPU 9950X runs with unchanged host-cache policy,
exact persisted bytes, e2fsck, affinity and image/counter evidence. Writes include
all allocation barriers and final fsync; reads include byte verification.

| 8-MiB fresh-file sample | AHCI | NVMe |
| --- | --- | --- |
| Write plus fsync | 41.6 ms | 35.6--35.8 ms |
| Read/verify passes | 30.0--30.8 ms | 30.5--32.6 ms |

Writes retain V5 throughput. Large sequential reads are slower than V5's
15.2--20.6 ms (AHCI) and 15.5--17.1 ms (NVMe). The new path fills canonical inode
pages through physical extents, manages sub-page ownership, and bounds inode
residency to 4 MiB per filesystem. Logical multi-page fill/readahead and finer
concurrency remain V7 tuning work; these measurements do not justify a read-speed
improvement claim. Cache-fitting 2-MiB repeat reads took about 2.9--3.5 ms.

Early V6 samples exposed newest-page eviction, unconditional clean-retirement
fences, predictor resets and full-cache/list scans per eviction. Oldest-page
selection, conditional fences, preserved forward speculation, indexed interval
retirement and intrusive residency indexes removed that avoidable work. Earlier
`build/storage-v6-*` directories retain those diagnostic comparisons.

Cache fill/read-request counters now include inode callbacks as well as physical
callbacks, so their totals are not directly comparable to the physical-only V5
counts as hardware I/O counts. The fixtures report zero fill errors and pressure;
filesystem checks and exact readback passed, including concurrent files and
changed-pattern overwrite. These remain virtual-device samples, not hardware or
Linux/FreeBSD comparisons.


### V7 initial runtime-controlled samples (2026-11-05)

`build/storage-v7-batch-{ahci,nvme}` records pinned two-vCPU runs with native
`vm.readahead_pages=16` readback and the complete kernel control catalog. These
include bounded demand warming and GPR-only RAM copies, before finer filesystem
locking. AHCI 8MiB write+fsync was 42.4–42.6ms and read/verify 27.9–32.9ms;
NVMe write+fsync was 34.0–36.0ms and read/verify 26.8–27.3ms. Each run verified
persisted bytes and passed independent e2fsck. These small samples do not establish
performance parity or recover V5's read results; retain them as an intermediate
checkpoint, not a completed V7 performance claim.

Use `STORAGE_BENCH_SYSCTL="vm.readahead_pages=0 vm.dirty_percent=50"` to select
runtime settings before measurement. The command checks readback, and serial output
records actual values, bounds and generations. See [runtime tuning](runtime-tuning.md).

### V7 final concurrency samples

`build/storage-v7-final-{ahci,nvme}` retains sequential pinned two-vCPU runs,
settings, affinity and exact persisted-byte/e2fsck checks. These include independent
ext2 mutation sessions, shared publication credits, deferred overwrite epochs and
logical layout-window reuse. All times include the same byte verification as V6.

| 8-MiB fresh-file sample | AHCI | NVMe |
| --- | --- | --- |
| Write plus fsync | 54.7--55.4 ms | 45.1--45.4 ms |
| Read/verify passes | 28.6--33.2 ms | 24.1--26.3 ms |

NVMe reads improved relative to the V6 samples, but fresh-file writes regressed
on both transports. Per-operation staging, group admission and publication
coordination have costs; these samples do not isolate their individual contribution.
Do not describe V7 as an across-the-board throughput improvement. AHCI's
`build/storage-v7-final-ahci-tuned` repeats the workload with
`vm.file_cache_pages=1984` instead of 1024 (readahead remains 16): writes took
54.6--54.7 ms and reads 29.7--32.9 ms. Increasing residency alone did not resolve
the regression. Runtime controls now permit further comparisons without special
kernel builds.

The live publication peak was one in these small-file fixtures. They do not prove
parallel scaling across allocation groups; the separate forced-overlap host test
and live shared-credit test qualify the mechanism. Wider independent-group
workloads and profiling the write regression remain performance follow-up work.
These are virtual-device measurements, not native hardware qualification.


### V9 reclamation measurements

`fsbench NEW_FILE MiB remove` writes/fsyncs and verifies a newly created file,
closes it, then reports `unlink_ns` separately. The storage runner uses this mode
for an 8-MiB file, or STORAGE_BENCH_LARGE when specified, before its retained-file
persistence check. The file must not preexist; this mode never removes arbitrary
existing input. Kernel controls are captured before measurement.

`test-ext2-reclaim-large` and `test-ext2-reclaim-fragmented` exercise the production
mutator on disposable 6-GiB images with a fully allocated 4-GiB victim. At a 4096
block target they require 258 and 1113 counted barriers respectively; all surviving
neighbor bytes and e2fsck pass. Their mmap-backed host callback does not issue a
hardware flush for each barrier. Host elapsed times (about 126--133 ms in the
initial samples) therefore measure algorithm work plus host effects, not device
latency or real durability. Do not compare them directly with guest unlink times.


Pinned two-vCPU 9950X AHCI run `build/storage-v9-reclaim` measured a 4-GiB
file's write+fsync at 29.94 s, verification reads at 14.84/14.70 s, and closed-file
unlink (including reclamation) at 0.282 s with fs.ext2.reclaim_blocks=4096. This is
a virtual-device sample, not a native SSD guarantee or a matched old-kernel speedup.
The runner retains settings, command/affinity evidence and independent readback/fsck.

`orphan` times unlink while retaining an open descriptor, then final close;
`truncate` times shrinking a verified file to zero. The separate
build/storage-v9-lifecycle-functional run passed these modes and exact persisted
bytes/e2fsck. It is functional evidence, not a pinned latency comparison. The
large run's redundant slow bytewise verifier was stopped after independent bulk
readback passed; independent-readback.json records every retained file's size and
hash. Subsequent fixtures use the oracle-tested bulk verifier.


### V10 reservation and range preparation (2026-11-06)

`build/storage-v10/` records the pinned two-vCPU AHCI/KVM 4-GiB workload with
`fs.ext2.reservation_blocks=64` and `fs.ext2.reclaim_blocks=4096`. Affinity checks
at both ends confirm vCPUs 1/2 and helpers 0/8/16/24 on the 9950X. The target exits
successfully after exact offline verification of every retained file and clean
e2fsck. Writes include allocation barriers and final fsync; reads verify bytes.

| 4-GiB operation | V9 historical sample | V10 sample |
| --- | --- | --- |
| Write + fsync | 29.33–29.94 s | 27.56–28.64 s |
| Read + verify | 14.70–15.15 s | 13.44–13.88 s |
| Closed-file unlink | 0.282 s | 0.260 s |

The same V10 run checks open-unlink/final-close and truncate on 8-MiB files
(0.372/1.525 ms and 1.457 ms). These are virtual-device samples with preserved
host-cache policy, not cold-device measurements or a statistically repeated speedup
claim. Fresh allocation remains synchronous; V11's persistence scheduling is
separate work.

Deterministic host tests give stronger algorithm evidence: alternating eight
single-block writes to two files gives seven physical discontinuities with hints
disabled, zero with 64/256-block windows. A sixteen-block fresh write visits two
allocation groups/bitmaps, including the indirect block, rather than seventeen
one-block allocation passes. Full/fragmented images, unpublished ENOSPC rollback,
concurrent sessions and independent e2fsck still pass. Runtime zero bypasses data
hints; retained windows may continue to guide metadata placement until evicted.

The smaller pinned NVMe workload in `build/storage-v10-nvme/` also passes exact
persisted-byte verification and e2fsck, including removal, open-unlink/final-close
and truncate. Writable-root UEFI reboot, shutdown and ACPI button tests pass
separately (`build/v10-power.log`). The full host suite, required MWAITX/AUTO/PAUSE
profiles and live indexed ext2/FAT32 mapping tests qualify functional integration.


### V11 dirty indexing and scoped completion (2026-11-06)

`build/storage-v11/` and `build/storage-v11-nvme/` retain sequential pinned
AHCI/NVMe runs, effective settings, verified affinity, exact persisted-byte checks
and clean e2fsck. The new default is `vm.dirty_age_ms=100`; allocation/growth
barriers remain synchronous. Per-file fsync no longer drains unrelated data.

| AHCI 4-GiB operation | V11 wall time | Process CPU time |
| --- | --- | --- |
| Write + fsync | 28.17–28.52 s | 14.36–14.98 s |
| Read + verify | 13.30–13.51 s | 7.49–7.65 s |
| Closed-file unlink | 0.264 s | Not sampled |

This is effectively unchanged from V10's sequential growth timings. The whole
AHCI workload records 663217 cache backend write requests in both stages;
fences are 263671 versus 263668, with zero fill errors, pressure or throttles.
These are cache request/fence counters, not necessarily hardware command counts.
NVMe fresh 8-MiB write+fsync samples are 42.60–45.58 ms. No Linux/FreeBSD parity,
native-device improvement or statistically significant speedup is established.

`fsbench` adds `cpu_ns` to write+fsync and read/verify lines. It uses the process
CPU clock: kernel time charged to that process is included, but separate cache,
driver and service workers are not. Wall measurements still include completion
through fsync and byte verification. CPU time is not total system work.

Deterministic production cache tests establish the intended structural gains:
range completion leaves unrelated pages dirty, failed dependencies do not start
later writes, newer versions/new pages survive older fences, per-device credits
aggregate sibling files, and device turns alternate before returning to another
file on the first device. Pressure bypasses dirty age. These tests run in required
MWAITX, AUTO and masked service profiles. Full host, live indexed ext2/FAT32 and
writable-root UEFI power tests pass separately. V12–V14 retain readahead, dynamic
budgets and narrower-lock work; new metadata deferral requires another recovery
review.


### V12 canonical range fills and logical readahead (2026-11-06)

`build/storage-v12/` records the pinned two-vCPU AHCI 4-GiB workload with
`vm.read_inflight=4`, effective controls, verified affinity, exact persisted-byte
checks and clean e2fsck. The host and placement match the recorded V11 run.

| AHCI 4-GiB operation | V12 wall time | Process CPU time |
| --- | --- | --- |
| Write + fsync | 27.95–27.98 s | 14.20–14.52 s |
| Read + verify | 9.16–9.78 s | 4.71–4.92 s |
| Closed-file unlink | 0.264 s | Not sampled |

Read wall time is lower than V11's 13.30–13.51 s; write and unlink times remain
similar. Process CPU time excludes the speculative reader and device workers,
so moving work there is not evidence of an equivalent reduction in total CPU.
This is a historical pinned VM comparison, not a statistical or native-device
throughput claim.

Across the workload, cache fills drop from 8450815 to 4217949 and cache backend
read requests from 4528012 to 269431. These count canonical/physical cache work,
not hardware commands: contiguous ranges merge and fragmented ranges may submit
several commands. Logical readahead completes 262495 of 263404 queued windows;
ordinary residency eviction preserves the predictor. Fill errors, allocation
pressure and throttles are zero. Writes (2772633), backend write requests
(663217) and fences (263671) are unchanged, preserving metadata ordering.

The production block helper's host tests establish merging, depths one/four,
reserved demand credits, whole-plan validation, partial-submit drainage and
retained uncertain ownership. Runtime cache tests force stale selected jobs,
refused admission, failed range retries and clean-only speculative headroom.

`build/storage-v12-nvme/` retains the corresponding pinned 8-MiB NVMe lifecycle
run, effective controls, affinity checks, exact persisted bytes and clean e2fsck.
It qualifies the shared read path on NVMe; it does not establish hardware
queue-depth scaling or physical-device performance.


## Linux and FreeBSD comparison fixtures

`make benchmark-storage-linux` builds the standalone `fsbench` source into a
minimal initramfs and boots the current host kernel under KVM.
`STORAGE_PEER_KERNEL=/boot/vmlinuz-VERSION` selects another installed kernel;
its matching modules must be available. The current fixture expects the host's
static BusyBox, GCC, cpio, modprobe and zstd tools. The measured host kernel uses
its ext4 compatibility driver for ext2, not the separate legacy ext2 driver.

`make benchmark-storage-freebsd` uses the checksum-pinned FreeBSD 15.0-RELEASE
image prepared for the network peer tests and its native ext2fs driver. Its boot
disk is snapshot-only; the ext2 data disk is disposable. The fixture needs
xorriso and the prepared image under `build/network-peers`.

Both targets use two 9950X vCPUs (1/2), helper CPUs 0/8/16/24, 1 GiB RAM,
Q35/AHCI, writeback host caching, 512-byte logical sectors and a 128-MiB ext2
filesystem with 4-KiB blocks. The workload matches Tunix's two 8-MiB files,
three paired read runs, overwrite, parallel writes and remove/orphan/truncate
cases. Offline checks verify exact bytes and e2fsck, and results retain kernel,
source and affinity identity. No host disk is formatted or mounted.

These are matched source/workload comparisons, not identical OS configurations:
compiler/libc, filesystem population, boot device, IOMMU policy and persistence
strategies differ. Tunix still fences allocation/reachability edits synchronously;
Linux and FreeBSD may defer different metadata. Removal timings alone therefore
do not compare equivalent durability. Read verification includes CPU work, and
small-file warm-cache results do not establish large-file/device bandwidth.


Use `STORAGE_BENCH_LARGE=4096` on either peer target to add the same 4-GiB
retained-file and closed-file removal workloads as Tunix. The disposable ext2
image grows to 5 GiB while guest RAM remains 1 GiB. Preserve each result with
`STORAGE_PEER_OUTPUT=build/NAME`. For example:

```sh
make benchmark-storage-linux STORAGE_BENCH_LARGE=4096 STORAGE_PEER_OUTPUT=build/storage-peer-linux-large
make benchmark-storage-freebsd STORAGE_BENCH_LARGE=4096 STORAGE_PEER_OUTPUT=build/storage-peer-freebsd-large
```

These run sequentially, including offline checks. The 4-GiB retained file receives
both in-guest byte verification and independent post-shutdown verification.

### Large-file peer results (2026-11-06)

Both peer runs passed exact offline bytes, clean e2fsck and affinity checks.
Each contains two fresh 4-GiB creates, four complete read/verify passes and one
closed-file unlink; the second file remains for independent verification.

| 4-GiB operation | Linux 7.2.13 host kernel, ext4-on-ext2 | FreeBSD 15.0-RELEASE ext2fs |
| --- | --- | --- |
| Write plus fsync | 1.010–1.016 s | 2.735–2.755 s |
| Read plus verify | 2.226–2.490 s | 3.022–3.036 s |
| Closed-file unlink | 0.00227 s | 0.1111 s |

Evidence: `build/storage-peer-linux-large/` and
`build/storage-peer-freebsd-large/`. Write process CPU time is about 1.006–1.013 s
on Linux and 2.075–2.095 s on FreeBSD. Read/verify process CPU time is
2.226–2.490 s and 2.386–2.456 s respectively. Device and background-worker CPU
are not included. The Linux kernel version, module configuration and checksum
are recorded with the result; this is not a claim about every upstream kernel.

These guests share the same virtual AHCI and host page-cache path. Their figures
are not native SSD throughput. The working set exceeds guest RAM, but host caching
remains enabled equally. The unlink column does not impose an additional fsync
of the containing directory and must not be read as equivalent crash durability.

### V13/V14 cache and locking results

The final two-vCPU AHCI run is `build/storage-v14-large-parallel/`, with normal
cache defaults, `vm.parallel_reads=1` and optional domain timing enabled. It
retains effective controls, launch/image identity, verified affinity, counters,
exact persisted bytes and e2fsck results.

| 4-GiB operation | Tunix V13/V14 wall time | Process CPU time |
| --- | --- | --- |
| Write plus fsync | 27.126–27.416 s | 13.726–13.974 s |
| Read plus verify | 9.179–9.641 s | 4.608–4.717 s |
| Closed-file unlink | 0.265 s | Not sampled |

V12's historical samples were 27.95–27.98 s writes, 9.16–9.78 s reads and
0.264 s unlink. These results preserve streaming performance while expanding
residency; they are not a statistical claim of a large speedup. The earlier V14
candidate regressed writes to 34 s. Removing unnecessary all-shard accounting,
widening lookup tables to match residency and locking only affected shards for
exact-range invalidation removed that regression. Intermediate results under
`build/storage-v14*` are diagnostic checkpoints, not final performance claims.

A controlled cache-fitting comparison (`vm.file_cache_pages=6144`, otherwise
matching 128-MiB fixtures) is retained in `build/storage-v14-resident-serial/`
and `build/storage-v14-resident-parallel/`. Twelve paired 8-MiB read/verify passes
had medians 9.14 ms with shared reads disabled and 9.24 ms enabled. Cumulative
profiled exclusive-domain waits decreased from 57.35 ms to 14.02 ms, and the
observed simultaneous-reader peak increased from one to two. The lock narrowing
works, but this fixture does not establish higher application throughput.

With the default 4096-page per-filesystem ceiling, the two files plus executable
and other data exceed residency: shared readers can interleave eviction streams
and perform worse. Choose a fitting budget for warm-cache comparisons and retain
`vm.parallel_reads=0` as the control. Larger residency alone does not solve
working-set thrashing. The separate host ext2 concurrency fixture proves overlap
of independent allocation-group commits; these live paired files do not imply
distinct allocation groups or scaling beyond two vCPUs.

The large-file peer comparison remains a substantial gap: Tunix writes are about
10 times FreeBSD and 27 times Linux in this virtual configuration. Read/verify
wall time is about three times FreeBSD and four times Linux. Tunix also spends
considerably more process CPU time. This workload retains approximately 264000
cache fence calls across both large creates and the other operations: allocation
and reachability edits remain synchronously ordered. Cache fence counts are not
hardware-command counts and do not isolate the whole gap. Reducing metadata
persistence boundaries is part of the approved V15 shift to Linux-style buffered
I/O. The current fences are not a required long-term performance tradeoff;
explicit synchronization and error reporting must remain correct as they change.
No journaling, deferred orphan removal, swap, parallel cold fills or new hardware
queue topology is claimed by V13/V14.


### V15.3 buffered write preparation

V15.3 omits old-data reads for full ext2 block replacements and promotes committed
physical-cache bytes into canonical inode pages when resources permit. Partial
writes and physical metadata neighbors retain preservation reads. The default
4096-page per-filesystem residency budget remains bounded; larger workloads still
use the physical-cache fallback. This stage does not merge canonical writeback.

The same pinned 160-MiB AHCI profile used for V15.2 gives these individual samples:

| Stage | Create + fsync | Overwrite + fsync | First read without verification |
| --- | ---: | ---: | ---: |
| V15.2 | 0.541 s | 2.256 s | 0.281 s |
| V15.3 | 0.593 s | 0.600 s | 0.238 s |

Overwrite improves about 3.8 times in this sample; creation is about 10% slower.
Canonical promotion adds work on creation, and these are single diagnostic runs,
not a measured statistical regression or an isolated attribution of each change.
The 9950X profiles use two vCPUs pinned to 1/2, helpers 0/8/16/24, 1-GiB guest RAM,
4-KiB ext2 blocks and AHCI with host cache=writeback. Runs are sequential without
builds or stress. Affinity and independent persisted-byte/e2fsck checks are retained
under `build/v15-3-storage-160/`.


The 4-GiB run in `build/v15-3-storage-4096/` uses the same pinned profile and
5-GiB disposable ext2 image as [the earlier comparison](storage-gap.md):

| Tunix implementation | Create + fsync | Overwrite + fsync | First read without verification |
| --- | ---: | ---: | ---: |
| Pre-V15 batched preparation/RAM copies | 24.982 s | 51.029 s | 6.058 s |
| V15.3, including V15.2 buffered metadata | 12.467 s | 11.791 s | 5.981 s |

These samples improve creation about 2.0 times and overwrite about 4.3 times.
The comparison combines V15.2's changed persistence policy with V15.3, rather
than isolating this stage. Parent-directory synchronization now runs outside the
timed file operations; file fsync is included. Most writeback still occurs during
the write phase under pressure. Process kernel CPU was 9.497 s for creation and
8.729 s for overwrite; user CPU was about 0.566 s for each. A separate 4-GiB
create/read/remove case took 0.196 s to unlink. The Linux and FreeBSD numbers in
the earlier report remain substantially faster; they were not rerun for V15.3.
Canonical writeback batching, background/pressure fences and transport concurrency
remain material gaps. These virtual-device results do not qualify native SSD
performance or power-loss behavior.


Across the complete 4-GiB fixture (including its separate create/remove case,
small files and both large write phases), ATA traces count 536271 reads, 218814
writes and 24906 flushes. The earlier pre-V15 fixture counted 602709, 1711861 and
329274 respectively. These are whole-workload commands, not phase-isolated
measurements; in particular they do not identify how many reads fetched old data.
Full-block read-refusal tests provide that behavioral proof separately. Flushes
have fallen substantially but remain frequent enough to justify V15.4/V15.5.

Qualification passed the full host suite and ext2 mutation fixtures, indexed
1-KiB AHCI/AMD, 2-KiB AHCI/Intel and 4-KiB NVMe/AMD ext2, FAT32 UEFI regression,
ext2-root reboot/shutdown/power-button persistence, required MWAITX/AUTO/masked
service profiles and `FS_SYNC=1` ext2. Final live AHCI/ext2, NVMe/ext2 and FAT32
runs include the new failed-copy/short-prefix and full-page shared/private mmap
checks. Both benchmark images pass independent exact-byte/e2fsck checks; the
Doxygen build has no warnings. Logs are `build/v15-3-*.log`. No physical N100
validation or new Linux/FreeBSD peer run is claimed for this stage.


### V15.4/V15.5 completion and dirty pressure

The default pinned 160-MiB AHCI profile gives these individual diagnostic samples:

| Stage | Create + fsync | Overwrite + fsync | First read without verification |
| --- | ---: | ---: | ---: |
| V15.3 | 0.593 s | 0.600 s | 0.238 s |
| V15.4/V15.5 reclaim-qualified sample | 0.520 s | 0.498 s | 0.241 s |

Creation is about 1.14 times faster and overwrite about 1.20 times faster in these
samples; the read sample is similar. These are not repeated statistical
measurements. The setup remains two vCPUs on 9950X CPUs 1/2, helpers 0/8/16/24,
1-GiB guest RAM, 4-KiB ext2 blocks and host cache=writeback. VMs run sequentially
without builds/stress. Device writes can complete and release dirty ownership
before a persistence fence; fsync remains inside the timed file operation and
parent-directory sync stays outside it. AHCI is still serialized/non-NCQ.
Evidence is under `build/v15-45-final-160/`; the earlier diagnostic sample is
retained under `build/v15-45-storage-160/`. The subsequent linear domain-selection
cleanup is included in the final 4-GiB sample below.


The final 4-GiB profile in `build/v15-45-final-4096/` includes the linear domain
selection and target-only reclaim cleanup:

| Stage | Create + fsync | Overwrite + fsync | First read without verification |
| --- | ---: | ---: | ---: |
| V15.3 | 12.467 s | 11.791 s | 5.981 s |
| V15.4/V15.5 | 12.751 s | 12.362 s | 5.979 s |

This sample shows no large-file throughput gain: creation is about 2% slower and
overwrite about 5% slower. Process kernel CPU was 9.785 s for creation and 9.366 s
for overwrite, versus 9.497/8.729 s in V15.3. Application user CPU remains about
0.57 s. Completion/fence separation is implemented, but it does not remove cache,
allocation/publication, copying or transport CPU costs. Dirty-policy overhead is
also present; these samples do not isolate its contribution. The earlier Linux/
FreeBSD gap remains, and no new peer or physical-device result is claimed.

Whole-workload ATA commands changed from V15.3's 536271 reads, 218814 writes and
24906 flushes to 536328 reads, 205811 writes and **154 flushes**. This includes
small files, concurrent files, both large creates and the large overwrite; it is
not a per-phase count. The separate 4-GiB unlink took 0.188 s. Both default image
sizes pass independent persisted-byte and e2fsck checks, with verified affinity.
An intermediate 4-GiB capture is retained in `build/v15-45-storage-4096/`; it exposed
unnecessary clean-neighbor writeback/revocation work removed before the final run.

`build/v15-45-storage-pressure/` additionally passes with an 8-MiB profile and
`vm.writeback_pages=8 vm.dirty_device_pages=128 vm.dirty_background_percent=1
vm.write_inflight=1 vm.dirty_pause_us=0`. This qualifies bounded progress and live
knob application under a small dirty budget; it is not a default-performance
comparison. The pause setting also disables early producer help, while retaining
hard admission and background progress.

Qualification includes the full host suite, asynchronous block-write and cache
policy tests, indexed 1/2/4-KiB ext2 on AHCI/NVMe, FAT32, clean root power control,
required MWAITX/AUTO/masked service profiles, synchronous ext2 and the AHCI fault
matrix. A deterministic boot test redirties an already-written page while a later
page's completion is paused; its newer version survives without a fence. Other
boot tests cover bounded/range progress, empty-cache fsync after reclamation and
sticky fence errors. Focused filesystem reruns cover the final reclaim/selection
changes. Doxygen and whitespace checks pass. Logs are `build/v15-45-*.log`.
