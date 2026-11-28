# Storage-only measurements

The [final qualification and peer comparison](#follow-up-stage-5-qualification-and-peer-refresh)
is the current baseline. Earlier sections retain chronological measurements and
their limits; they do not describe current implementation gaps.

`fsbench NEW_FILE MiB [overwrite|remove|orphan|truncate|read|profile]` creates a fresh file exclusively (1 through 4096 MiB),
writes a deterministic offset-dependent pattern in 64-KiB calls, fsyncs, and
reads/verifies every byte twice. It explicitly synchronizes the parent directory
after namespace changes and the file after truncate, outside the reported
operation timings. It retains the file even on failure for diagnosis.
Existing files are never opened for modification. `profile` adds overwrite,
per-operation user/kernel CPU accounting and a third read without verification
in each phase. See [the original 4-GiB investigation](storage-gap.md) for historical
results and controls. `read` opens an existing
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

The initial V0 measurements below established a baseline. Controlled cold-cache
reads, random I/O and explicit latency histograms remain separate workload extensions;
later failure/recovery coverage is recorded with each qualified implementation.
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

### V15.6 selective synchronization

Final individual samples retain the preceding 9950X placement (vCPUs 1/2,
helpers 0/8/16/24), two guest CPUs, 1-GiB RAM, 4-KiB ext2, AHCI and host
cache=writeback. Runs are sequential without concurrent builds/stress; affinity
is verified at both measurement boundaries. Times include explicit file fsync;
parent-directory synchronization remains outside the timed operation.

| Stage / workload | Create + fsync | Overwrite + fsync | First read without verification |
| --- | ---: | ---: | ---: |
| V15.4/V15.5, 160 MiB | 0.520 s | 0.498 s | 0.241 s |
| V15.6, 160 MiB | 0.534 s | 0.496 s | 0.255 s |
| V15.4/V15.5, 4 GiB | 12.751 s | 12.362 s | 5.979 s |
| V15.6, 4 GiB | 12.702 s | 12.268 s | 5.949 s |

Throughput is essentially unchanged in these samples; they are not repeated
statistical measurements. The clear change is synchronization scope and fence
count. Whole-workload ATA flushes fall from 151 to **24** for the 160-MiB fixture,
and from 154 to **24** for 4 GiB. Final 4-GiB command counts are 536237 reads and
205729 writes. These include all fixture phases, not only one large-file write.
`cache::fence()` preserves epoch/poison/serialization checks while fencing completed
writes without draining unrelated dirties. The final cache snapshots count 21
fence callbacks inside the measurement interval; boot boundaries explain why that
is not the entire ATA trace count.

The final 4-GiB create spends 9.723 seconds in process system CPU and 0.574 seconds
in user CPU; overwrite spends 9.239/0.576 seconds. Their final fsync calls take
5.05/5.17 ms. Unlink takes 0.189 seconds. This does not identify a dominant layer:
filesystem/cache work, staging/copies and block scheduling all contribute to
kernel time. AHCI still has one active non-NCQ command per port; an otherwise
matched NVMe comparison should precede attributing the remaining gap to ext2.
No new Linux/FreeBSD or physical-device performance result is claimed here.

Both final fixtures pass independent persisted-byte verification and e2fsck.
Evidence is in `build/v15-6-final-160/` and `build/v15-6-final-4096/`: serial,
launch/image hashes, affinity, cache counters, command traces and fsck reports.
Intermediate diagnostic samples in `build/v15-6-storage-{160,4096}/` predate the
final generic fence-accounting wrapper; their cache fence counters omit those
boundaries, so use the ATA traces for those runs. Generated duplicate disk images
were removed after validation; concise evidence is retained.

### NVMe comparison after V15.6

The current NVMe driver was measured without optimization changes using the same
160-MiB/4-GiB profiles, 4-KiB ext2, 1-GiB guest RAM, two vCPUs on host CPUs 1/2,
helpers 0/8/16/24 and QEMU cache=writeback. The two VMs ran sequentially without
concurrent builds/stress. Both boot logs report **two negotiated I/O queues** and
a 64-KiB transfer limit. Start/end affinity checks passed.

| Transport / workload | Create + fsync | Overwrite + fsync | First read without verification |
| --- | ---: | ---: | ---: |
| AHCI, 160 MiB | 0.534 s | 0.496 s | 0.255 s |
| NVMe, 160 MiB | 0.528 s | 0.522 s | 0.296 s |
| AHCI, 4 GiB | 12.702 s | 12.268 s | 5.949 s |
| NVMe, 4 GiB | 13.746 s | 13.153 s | 7.520 s |

NVMe does not close the gap in these individual samples. The 4-GiB create and
overwrite are about 8% and 7% slower, and the read-only pass about 26% slower.
These are diagnostic samples, not a statistical ranking of transports or a
physical SSD benchmark. The retained trace option records ATA commands (only
boot-device traffic in the NVMe runs); it does not measure NVMe command counts,
queue occupancy or completion latency. Those need separate instrumentation.

NVMe's 4-GiB create reports 10.883 seconds of process system CPU and 0.571 seconds
of user CPU; overwrite reports 10.209/0.578 seconds. These are `RUSAGE_SELF`
measurements: separate kernel driver/writeback workers are not included. Final
fsync takes 6.53/6.31 ms; the separate unlink takes 0.186 seconds. Both cache-counter
captures report 21 fence callbacks inside the workload interval, matching AHCI's
interval count. Neither fences nor caller CPU alone locate the bottleneck.

Inspection identifies a concrete copy-path difference: NVMe's
`kernel/drivers/storage/nvme/runtime.cpp` still uses byte-at-a-time loops for
staging/DMA/read-result copies, including copies under the shared namespace mutex.
The built object retains byte loads/stores; AHCI uses the ERMS/FSRM-aware
`x86::copy_ram` helper. Replacing those loops with the existing qualified helper
is a focused follow-up before evaluating AVX or broader queue redesign. Other
candidates remain the two reserved writeback slots, submit-then-drain batches,
shared namespace bookkeeping and BSP-routed interrupts. No candidate's individual
cost has been isolated by this comparison.

Both runs pass independent persisted-byte verification and e2fsck. Evidence is
under `build/v15-6-nvme-160/` and `build/v15-6-nvme-4096/`, with runner logs beside
those directories. Serial, affinity, cache counters, launch/image hashes and
fsck reports are retained; duplicate generated disk images were removed after
validation. No kernel/driver changes were made for these measurements.

## V15.7: NVMe layer attribution

The NVMe staging helper now uses `x86::copy_ram`, the existing GPR-only ERMS/FSRM
implementation, for owned RAM. MMIO and checked user copies retain their own
interfaces. An indexed NVMe/ext2 persistence test passed before profiling; no
copy-only intermediate benchmark was run.

`vm.storage_profile=0` is the default. Values 1–8 select diagnostic banks shared
by all threads. `fsbench ... profile` separates create (2), its verified/read-only
passes (3/4), overwrite (5), and its verified/read-only passes (6/7); 1 captures
other activity and 8 is reserved for the accounting self-test. Runtime selection
uses the existing privileged sysctl interface. The first nonzero selection
allocates counters for the online CPUs before enabling collection. Disabling
collection retains the counters for in-flight completions and later snapshots.
A boot that never enables profiling allocates no counter arrays. This is a private debug-fixture
layout, not a new application observation ABI.

Scopes record elapsed time and current-thread user+kernel CPU time, excluding IRQ
and descheduled time. Nested scopes subtract children from exclusive time;
**do not add inclusive times or overlapping workers' wall times**. Rows are
sharded by the completion CPU. Byte counters describe caller-specified payloads
or capacities, not DRAM traffic: a cache acquire records one 4-KiB page even if
only one metadata byte is subsequently copied. Snapshotting stops every guest CPU and rejects
layout drift or invalid samples. No RPC, allocation or hot-path printf is needed.
A request carries its original bank through NVMe queue/completion events; worker
CPU scopes use the bank active when work starts, so phase boundaries are not exact
causal partitions of background work. Latency histograms use buckets below 2 us,
2–4 us, 4–8 us, etc.; the last includes all values at least 32768 us.

NVMe queue depth is sampled at SQ publication, not averaged over time. Queue wait
ends at worker intake; publication-to-observed-CQ time includes doorbell batching,
emulation, interrupts and worker scheduling. Neither is pure hardware latency.
Queue indices aggregate controllers; this fixture has exactly one controller.
QEMU trace overlap is different again: IO-command entry to completion enqueue.
`tools/storage_profile_report.py` summarizes the nested counters and
`tools/storage_trace_report.py` summarizes command sizes/overlap. Profiling adds
work, especially to tiny metadata accesses; use a disabled control for throughput.

### First attribution pass

`build/v15-7-nvme-deep-4096/` passed offline bytes, fsck and affinity verification,
with no invalid accounting samples. The instrumented 4-GiB profile measured:

| Observation | Create | Overwrite |
| --- | ---: | ---: |
| Managed-page allocations | 131,643 / 38.502 GiB | 131,072 / 38.500 GiB |
| Allocation/mapping CPU | 2.781 s | 2.968 s |
| Physical-cache read calls | 7,022,637 | 15,853,425 |
| NVMe staging-copy CPU / bytes | 0.158 s / 8.037 GiB | 0.156 s / 8.016 GiB |
| Checked user-copy CPU | 0.187 s | 0.185 s |
| Final fsync elapsed | 3.843 ms | 3.866 ms |

`ConcurrentWrite` occupies 557,144 bytes before allocation rounding. Each 64-KiB
write constructs and destroys that workspace plus its transfer buffer. The
allocator maps zeroed pages for large allocations and retires them with TLB
shootdowns on release. This is repeated 65,536 times for a 4-GiB file. The 38.5-GiB
figure measures cumulative temporary allocation, **not peak resident memory**.

Metadata is cached, but still costly: `Volume::map` walks indirect pointers and
`Volume::allocated` reads allocation bits through the cache repeatedly. A cache
hit does not remove the helper, admission and locking costs. Range mapping and
retained validated metadata would amortize those operations.

Canonical promotion deliberately skips replacement when its residency budget is
full. Most of this large sequential write therefore remains in the physical
cache. Its flush path merges adjacent pages but synchronously drains each range;
the newer asynchronous canonical writeback path handles only a small fraction.
Both NVMe queues exist, but submission-sampled depth stays approximately one per
queue. More queues alone cannot repair an upstream path that seldom supplies work.

### Matching peers

The comparison guest uses upstream Linux 7.2.13 built with separate `EXT2_FS=y`
and `EXT4_FS=y`, with `EXT4_USE_FOR_EXT2` disabled. The development host's kernel
has only ext4-on-ext2. `tools/build-storage-linux.sh` reproduces the disposable
kernel from a checksum-pinned kernel.org archive; it installs nothing on the host.
Use `STORAGE_PEER_BUILTIN=1`, `STORAGE_PEER_KERNEL=.../arch/x86/boot/bzImage`,
`STORAGE_PEER_FS=ext2|ext4` and `STORAGE_BENCH_TRANSPORT=nvme` with the Linux target.
The FreeBSD target accepts the same transport variable.

The final comparison runs use two vCPUs pinned to host CPUs 1/2, helpers 0/8/16/24, 1-GiB guest RAM,
4-KiB ext2 blocks, the same deterministic 64-KiB fsbench workload, QEMU NVMe and
host `cache=writeback`. VMs run sequentially with no concurrent builds/stress.
Each result retains start/end affinity, commands, hashes, serial, trace summaries
and independent byte/fsck checks. These are diagnostic samples, not confidence
intervals or native SSD measurements; the host can cache the disk. Compilers,
libc, OS cache budgets, startup activity and fence/FUA policy differ.

| Peer | Create + fsync | Overwrite + fsync | First read-only pass |
| --- | ---: | ---: | ---: |
| Linux 7.2.13 ext2 | 1.174 s | 1.091 s | 0.882 s |
| Linux 7.2.13 ext4 on ext2 | 1.160 s | 1.058 s | 0.830 s |
| FreeBSD 15.0-RELEASE ext2fs | 2.728 s | 3.033 s | 2.993 s |

Whole-workload QEMU peak outstanding requests were 2 for the first Tunix profile,
71 for Linux ext2, 64 for ext4-on-ext2 and 27 for FreeBSD. Mean read command sizes
were 62.7/123.8/127.1/442.2 KiB respectively; write means were
61.4/121.6/124.5/74.6 KiB. These mix metadata and data requests, all phases and
startup traffic. Trace completion means enqueue, not guest consumption.
Linux reports translated strict AMD-Vi domains. FreeBSD reports no driver
attached to the emulated IOMMU: its result is not equivalent protection coverage.
Flush-command counts alone do not establish equal power-loss semantics.

Evidence: `build/v15-7-linux-ext2-nvme-4096/`,
`build/v15-7-linux-ext4-nvme-4096/`, `build/v15-7-freebsd-nvme-4096/`.
Linux's reference implementation uses generic buffered writes, `block_write_begin`,
`mpage_readahead`/`mpage_writepages`, and contiguous runs returned by
`ext2_get_blocks`; see the pinned source's `fs/ext2/file.c` and `fs/ext2/inode.c`.
The useful lesson is to reuse resident page/metadata state and feed batches through
an asynchronous pipeline, rather than merely swapping the transport or copy loop.

### Deeper CPU and mapping costs

`build/v15-7-nvme-detail-4096/` adds scratch construction/destruction, managed-page
release, TLB shootdown, block-map validation, staging and commit scopes. All
samples remained valid, and independent bytes/fsck/affinity passed. These timings
include instrumentation and are guest-accounted CPU, not host hardware cycles;
Tunix does not separately subtract KVM exit/host scheduling time from a running
thread's accounting.

| Instrumented CPU work | Create | Overwrite |
| --- | ---: | ---: |
| Allocate + free managed mappings, inclusive | 4.407 s | 4.453 s |
| TLB shootdowns, already included above | 1.622 s / 590,394 calls | 1.816 s / 624,126 calls |
| Transaction scratch construction + teardown, inclusive | 3.837 s | 3.841 s |
| Block-map walks | 1,052,906 | 2,097,152 |
| Allocation-bit validations | 4,198,748 | 9,434,040 |
| NVMe staging-copy CPU | 0.157 s | 0.157 s |

Rows overlap: **do not sum scratch, mapping and shootdown times**. The two managed
allocations per overwrite are its roughly 544-KiB transaction workspace and
64-KiB transfer buffer, rounded with heap metadata to 154 pages per syscall.
A fresh transaction workspace does not need new page tables on every operation;
a bounded reusable pool can retain operation isolation while eliminating that
mapping/zeroing/shootdown churn.

The first read-only pass likewise allocated/freed about 8.28 GiB of temporary
mappings for 4 GiB delivered: a per-read VFS transfer buffer and ordinary NVMe
request staging account for most of it. It issued 1,048,576 block-map walks,
3,144,680 allocation validations and 280,085 shootdowns. Read service workers
matter: their accounted CPU is absent from fsbench's process rusage, but present
in these scopes. The remaining pipeline is bounded to 64-KiB fills and is shallow.

### Priorities supported by the evidence

1. Reuse bounded ext2 transaction workspaces and VFS/NVMe staging storage. Reset
   ownership and transaction metadata between borrowers; preserve private failed
   preparation and uncertain-DMA retirement. Pooling is a lifecycle change, not
   permission to share active buffers between operations.
2. Map contiguous file runs while retaining validated indirect/bitmap state under
   existing layout/transaction exclusion. Avoid repeating tiny cache reads for
   each pointer and allocation bit. Invalidate retained proofs on layout/allocation
   changes; do not simply delete validation.
3. Make canonical buffered writes and merged asynchronous writeback the normal
   large-file path, including under residency pressure. The current optional
   promotion skips replacement once full, so the intended pipeline is bypassed.
   Replace whole-resident-list retirement scans with range-oriented lookup.
4. Then expand transport request sizes, maintain multiple requests in flight and
   refill credits on completions. Per-CPU software submission and hardware queues
   in the style of blk-mq are useful here, but will not remove filesystem scratch
   churn or per-block mapping work. Readahead needs a similarly sustained pipeline.

The measurements do not support prioritizing AVX memcpy or more NVMe queues in
isolation. Driver copies cost around 0.16 seconds per write phase; final fsync is
around 4 milliseconds. Neither explains the multi-second filesystem CPU gap.
These follow-ups are not silently included in V15.7's profiling work.

### Profiling-disabled control

`build/v15-7-nvme-control-4096/` uses the same compiled benchmark kernel and QEMU
trace events as the detailed run, with `vm.storage_profile=0`. Its snapshot has
no collected samples. Independent bytes, fsck and both affinity checks passed.

| 4-GiB operation | Tunix, profiling disabled | Detailed profiling | Linux ext2 |
| --- | ---: | ---: | ---: |
| Create + fsync | 12.155 s | 14.303 s | 1.174 s |
| Overwrite + fsync | 11.678 s | 15.758 s | 1.091 s |
| First read-only pass | 6.084 s | 7.306 s | 0.882 s |

Detailed tracing/scopes therefore distort throughput substantially: approximately
18% for creation and 35% for overwrite in these samples. Use the disabled column
for the OS comparison. Call counts/allocated bytes identify redundant work even
when timing tiny helpers perturbs their cost. Inclusive scratch lifetimes and
allocation/free totals localize multi-second work; they are not a promise of an
identical wall-time saving after pooling. Background overlap and host/KVM effects
must be remeasured after any change.

The previous unoptimized-NVMe samples were 13.746/13.153 seconds for create/overwrite.
The optimized-helper control improves on those samples but remains about 10–11x
slower than Linux ext2 for writes. This was not an isolated copy-only A/B run, so
not every timing difference should be attributed to the helper. The remaining
gap is primarily software preparation, mapping and cache/pipeline work, not final
fsync or NVMe staging-copy time.

### Qualification and reproduction

V15.7 qualification passed:

- Full host suite, including production ext2 mutation/concurrency, buffered stable
  snapshots, failed fences/error cursors, cache policy and profiler layout checks.
- Nested CPU/wall accounting across two parked kernel threads; required MWAITX,
  AUTO and masked service-execution profiles, including final reruns.
- NVMe normal, I/O error, timeout, DMA/command fault, failed flush, malformed CQE,
  overflow, denied group and shared-namespace refusal; Intel two-controller/four-CPU
  normal operation as well as the AMD profiles.
- AHCI containment matrix; indexed 1-KiB AHCI/AMD, 2-KiB AHCI/Intel and 4-KiB
  NVMe/AMD ext2 persistence; FAT32/Intel UEFI; NVMe-root UEFI reboot, shutdown and
  power-button persistence. Production objects retain the GPR-only contract.
- Abrupt VM stop after **unsynchronized** 32-MiB writes, with synchronized baseline
  files checked byte-for-byte before and after offline fsck repair. The expected
  unsynced inode block count, bitmap and free-count inconsistencies were repaired;
  the resulting filesystem passed a fresh read-only fsck. This does not simulate
  discarding the host/device volatile write cache or prove physical power-loss
  behavior. A normal synchronized fixture still requires an error-free fsck.
- Doxygen generation without warnings.

The unsynced case is reproducible with:

```sh
make -j32 test-storage-crash ROOT_TRANSPORT=nvme IOMMU_TEST_VENDOR=amd
```

For the instrumented performance fixture and its disabled control, run separately:

```sh
make -j32 benchmark-storage IOMMU_TEST_VENDOR=amd STORAGE_BENCH_TRANSPORT=nvme \
  STORAGE_BENCH_LARGE=4096 STORAGE_BENCH_PROFILE=1 \
  STORAGE_BENCH_SYSCTL=vm.storage_profile=1 STORAGE_BENCH_OUTPUT=build/storage-profile
make -j32 benchmark-storage IOMMU_TEST_VENDOR=amd STORAGE_BENCH_TRANSPORT=nvme \
  STORAGE_BENCH_LARGE=4096 STORAGE_BENCH_PROFILE=1 \
  STORAGE_BENCH_OUTPUT=build/storage-control
python3 tools/storage_profile_report.py build/storage-profile/*.profile.json
```

The detailed/control runs used the same boot-image SHA-256:
`ddfe9bf518246b3922260ba443db1dc3dc655a83e46ee5bc58d06e1a015391ba`.
The benchmark source used by the final peers and control is hashed in peer metadata.
Evidence is under `build/v15-7-*`, including per-profile logs, phase JSON, reports,
affinity and command metadata. Large deterministic disk images and full traces
were removed after independent verification and aggregation; retained
`retired-artifacts.json` and `trace-summary.json` preserve hashes and compact results.
No native N100 performance or new physical power-loss claim is made.

## V16.1: reusable operation storage

Ext2 sessions, VFS transfer buffers and ordinary AHCI/NVMe staging now borrow
bounded, CPU-preferred scratch mappings. Returns retain idle backing; pressure and
`trim_heap` reclaim it. Session constructors reset metadata and ownership on each
borrow. Driver retirement gates and prepaid writeback staging are unchanged.
See `vm-cache.md` and `runtime-tuning.md` for the API and retention controls.

The first profiling-disabled NVMe comparison used the same two-vCPU/1-GiB guest,
9950X CPUs 1/2 and helpers 0/8/16/24, AMD-Vi, writeback host cache and 4-GiB
workload as V15.7. VMs ran sequentially without concurrent builds or stress.
Each row is one matched run, not a statistical confidence interval or native SSD
measurement. Offline exact bytes, fsck and recorded affinity passed.

| 4-GiB operation | V15.7 control | V16.1 control | Elapsed reduction |
| --- | ---: | ---: | ---: |
| Create + fsync | 12.155032 s | 7.262297 s | 40.3% |
| Overwrite + fsync | 11.677843 s | 6.855498 s | 41.3% |
| First read-only pass | 6.083747 s | 5.222930 s | 14.1% |

The remaining gap to the retained Linux/FreeBSD baselines is substantial. Range
mapping, canonical writes under pressure and sustained asynchronous I/O remain
later V16 stages. This change does not introduce io_uring, zero-copy I/O or a new
block scheduler.

Functional coverage: full host suite; userspace; required MWAITX, AUTO and masked
service profiles; indexed ext2 with AHCI 1-KiB/AMD and 2-KiB/Intel blocks and
NVMe 4-KiB/AMD blocks; writable FAT32/Intel; all ten AHCI/AMD and ten NVMe/AMD
fault/ownership profiles. Bootstrap memory tests exercise no-shootdown warm reuse,
stale generations, size changes, failed growth and stack fallback, remote CPU
return and concurrent trim of active buffers. Doxygen built with zero warnings.

Evidence: `build/v16-1-nvme-control-4096/`; separate instrumented and 160-MiB
controls are recorded alongside it. Instrumented times must not replace disabled
control timings.

### V16.1 attribution

The separate `build/v16-1-nvme-deep-4096/` run passed exact bytes, fsck and
accounting validity (`invalid=0`). Compare its allocation counters with
`build/v15-7-nvme-detail-4096/`, which has the same detailed phase layout:

| Instrumented operation | V15.7 | V16.1 |
| --- | ---: | ---: |
| Create: managed allocations | 131,642 / 38.502 GiB | 571 / 2.23 MiB |
| Create: shootdowns | 590,394 | 571 |
| Overwrite: managed allocations | 131,072 / 38.500 GiB | 0 |
| Overwrite: shootdowns | 624,126 | 0 |
| Overwrite: scratch construction + teardown CPU | 3.841 s | 0.046 s |
| First read-only: managed allocations | 138,942 / 8.280 GiB | 24,206 / 95.25 MiB |
| First read-only: shootdowns | 280,085 | 48,372 |

These phases follow earlier fixture operations, so they measure warmed pools,
not a claim that initial pool growth needs no mappings. Read-side residual
allocations are mostly one-page extents; this does not eliminate every VM mapping.
Create/overwrite instrumented elapsed times were 9.329/10.573 s, compared with
7.262/6.855 s in the disabled control. Instrumentation still perturbs tiny helpers.

Overwrite retains 2,097,152 map walks, 9,434,040 allocation validations and
15,853,425 physical-cache reads. Their nested inclusive CPU times overlap; the
mapping and validation work remains a V16.2 target. Scratch reuse fixes the large
per-operation mapping cost but does not change metadata algorithms, residency
ownership or the shallow block pipeline.

The 160-MiB disabled control passed exact-byte and fsck checks: create+fsync
0.292572 s, overwrite+fsync 0.264045 s, first read-only 0.203191 s. All three
V16.1 benchmark runs used boot-image SHA-256
`d4e0117ac9b7645b66ca73032188852faa0ff2890e6bd23c5c57caf93c22fcef`.
Submission-sampled NVMe depth remains approximately 1.00 (peak 2); this stage
has not changed the queue pipeline. The Intel VT-d two-controller/four-vCPU
normal profile also passed, exercising shared scratch across independent devices.

The NVMe crash fixture passed: after abrupt VM termination with unsynchronized
writes, the synchronized baseline remained intact before and after offline fsck
repair. This retains the existing guest-crash scope, not physical power-loss claims.
Large images/full traces were removed after validation and aggregation;
`trace-summary.json` and `retired-artifacts.json` retain compact observations and
hashes alongside serial, command, affinity, fsck and profiler evidence.


## V16.2: range mapping and metadata reuse

The same sequential, pinned two-vCPU NVMe fixture passed exact persisted bytes
and e2fsck. These are single profiling-disabled emulator runs, not native SSD
measurements or statistical confidence intervals.

| 4-GiB operation | V16.1 | V16.2 |
| --- | ---: | ---: |
| Create + fsync | 7.262297 s | 6.135115 s |
| Overwrite + fsync | 6.855498 s | 4.305891 s |
| First read-only pass | 5.222930 s | 4.615209 s |

Separate instrumentation (`invalid=0`) recorded overwrite tree walks falling
from 2,097,152 to 133,171, allocation validations from 9,434,040 to 2,363,383,
and physical-cache read calls from 15,853,425 to 689,523. `ext2_map` now counts
actual slow tree walks/direct lookups; cached-leaf work remains in its enclosing
scope. Full staged metadata and read windows replace tiny reads, so fewer calls
does not imply fewer copied metadata bytes. Nested CPU scopes overlap.

Read-only managed allocations increased from 24,206 to 85,562 (mostly one-page
extents), with 171,119 shootdowns. Residency/descriptor churn remains a V16.3
investigation target; this stage does not solve the shallow device pipeline.
Overwrite needed one 137-page workspace growth rather than per-write mappings.

The 160-MiB control measured create+fsync 0.252214 s, overwrite+fsync 0.166034 s
and first read-only 0.176347 s. With `vm.range_mapping=0`, the legacy page callback
measured 0.259201/0.190869/0.203621 s; transaction metadata reuse stays enabled.
Both passed independent bytes/fsck checks. Evidence is retained under
`build/v16-2-nvme-{control-4096,deep-4096,control-160,page-160}` with commands,
affinity, serial output and compact trace/profile data. Verified deterministic
images and full traces are removed after aggregation, retaining artifact hashes.

Validation includes range clipping/holes/epochs/errors, corrupt indirect paths,
failed retirement invalidation, full host tests, live userspace, required MWAITX,
AUTO and masked service profiles, 1/2/4-KiB host ext2 tests, live indexed ext2
over AHCI/NVMe on both IOMMU profiles, writable FAT32 and a zero-warning Doxygen
build. The NVMe target then used its default 1-KiB fixture despite an
EXT2_BLOCK_BYTES override; V16.3 fixes that option and explicitly runs 4-KiB coverage.
The NVMe guest-crash fixture also preserved the synchronized baseline before and
after offline fsck repair following an abrupt stop with unsynchronized writes.


## V16.3: canonical buffered-write ownership

Buffered ext2 writes now prepare complete inode-page images before publication,
including files larger than the residency budget. The physical-to-inode promotion
path is removed. Reserved replacements are not mappable or visible to physical
alias routing until commit; failed preparation preserves the previous bytes.
Range retirement and a bounded reusable descriptor pool avoid per-page VM churn.

Sequential, pinned, profiling-disabled NVMe controls passed exact persisted bytes
and e2fsck:

| Operation | V16.2, 160 MiB | V16.3, 160 MiB | V16.2, 4 GiB | V16.3, 4 GiB |
| --- | ---: | ---: | ---: | ---: |
| Create + fsync | 0.252214 s | 0.274772 s | 6.135115 s | 7.239024 s |
| Overwrite + fsync | 0.166034 s | 0.202083 s | 4.305891 s | 5.236447 s |
| First read-only pass | 0.176347 s | 0.155819 s | 4.615209 s | 4.025112 s |

Canonical ownership still adds write CPU cost; this stage is not a write-speed
improvement. The first implementation was considerably slower (4-GiB create
11.377 s, overwrite 8.637 s). Indexed dirty-range lookup, reuse of already validated
private allocation proofs, and noncopying replacement reservation removed most
of that regression. These are single emulator runs, not statistical or native SSD
performance claims.

Separate profiling recorded valid accounting (`invalid=0`). First read-only
managed allocations/shootdowns fell from 85,562/171,119 to 18/36. Overwrite retained
V16.2's 133,171 slow tree walks and 2,363,383 allocation validations. Reservation
and per-page retirement still consumed approximately 0.638/0.528 seconds exclusive
CPU; writeback still sampled queue depth 1.00, peak 2, with roughly 63-KiB commands.
Those are targets for the shared pipeline and final tuning, not evidence that
canonical ownership alone closes the Linux/FreeBSD gap. Nested scopes overlap.

Evidence lives in `build/v16-3-nvme-{control-160,control-4096,deep-4096,pressure-fixed}`;
initial results are separately labeled `v16-3-initial-*`. Retain compact metrics,
affinity, commands, serial logs, fsck results and hashes after removing verified
large fixtures. Validation covers replacement cancellation/publication, semantic
sector-layout equivalence, mmap pressure, explicit live 1/2/4-KiB ext2, synchronous
ext2, FAT32, host policy/concurrency tests, required MWAITX/AUTO/masked service
execution and zero-warning Doxygen output.

The final low-residency qualification initially exposed a transient-lock bug:
with `vm.file_cache_pages=32`, background physical writeback could make every
nonblocking alias-retirement attempt fail, returning EAGAIN despite 32 cold,
unreserved pages. Sleepable retirement now waits for that serialization; pins
and dirty-state refusals remain explicit. Dedicated kernel contention tests cover
both publication and writeback locks. The timings above precede this targeted
retirement-wait correction; they are attribution controls, not a claim that every
artifact has an identical final source hash.

The corrected 32-page residency fixture passed concurrent reads/writes, 160-MiB
create/overwrite/read, unlink/orphan/truncate, exact persisted bytes and clean
e2fsck. Its create/overwrite/read timings are pressure evidence, not replacements
for the normal-budget controls above. Failed diagnostic logs remain separately
labeled; temporary tracing was removed after isolating the serialization race.

The final NVMe crash fixture preserved synchronized baseline bytes before and
after offline fsck repair following an abrupt stop with unsynchronized writes.
Full host tests and the live userspace/kernel contention tests passed after the
retirement correction; Doxygen reported zero warnings.


## V16.4: shared completion-driven cache pipeline

Physical-cache and inode-page adapters now share read/write completion refill,
ordinary bulk credits and prepaid progress fallback. Cache windows cover up to
64 read pages or 128 write pages independently of the 64-KiB device-command bound.
Callbacks retain their pages/layout admission through all accepted completions;
errors stop new work and uncertain tickets never replay.

The sequential pinned 160-MiB detailed run (`build/v16-4-nvme-deep-160`) passed
exact persisted bytes and clean e2fsck with valid accounting. During overwrite,
submission-sampled depth averaged 1.73/1.81 on the two hardware queues, peaking at
four, versus V16.3's approximately one/peak two. Its 320 canonical write-range
callbacks covered the 160 MiB; each command still averaged about 63 KiB. These
are instrumented occupancy observations, not profiling-disabled speed claims.

The wider read windows exposed a mismatch with the previous 32-entry spare
resident-descriptor pool: first read-only recorded 1,545 allocations and 3,085
shootdowns. The pool now retains one complete maximum fill window (64 descriptors),
still released under pressure and at domain destruction. Final V16 qualification
will remeasure this; the recorded detailed run precedes that sizing correction.

The separate 32-page residency fixture passed concurrent I/O, create/overwrite,
reads, unlink/orphan/truncate and independent persistence/fsck checks. Host tests
exercise out-of-order completion/refill, partial admission, ordinary-allocation
refusal with reserved progress, and error/uncertain-ticket drainage. Live coverage
includes userspace, partition I/O, indexed 1/2/4-KiB ext2 over AHCI/NVMe and both
IOMMU profiles, FAT32, two-controller/four-vCPU NVMe and required MWAITX/AUTO/masked
service execution. Doxygen builds without warnings.


## V16.5: queue-local NVMe transport

NVMe submission now selects CPU-local software lanes with independent ledgers,
workers and completion IRQs. A short namespace-wide epoch fence preserves flush
ordering across lanes without holding a global lock over payload copies. Ordinary
commands negotiate up to 256 KiB within an explicit 8-MiB controller DMA budget;
64-KiB prepaid requests remain the allocation-pressure fallback.

The 40-case AMD-Vi/VT-d, BIOS/UEFI matrix passed normal, command/DMA/timeout/flush
errors, malformed completions, overflow and ownership-refusal checks. Normal
runs used two controllers and four guest CPUs, observed IRQs on all four owners,
and independently verified 256-KiB writes. Separate Intel 48-bit and single-queue
runs also passed. Host tests cover cross-lane fences, cancelled barriers, MDTS/PRP
bounds and large-request fallback without replay.

Writable NVMe ext2 (4-KiB blocks) and FAT32 passed on both IOMMU profiles with
independent persistence/fsck checks. Mixed AHCI/NVMe reboot, shutdown and power
button handling passed. Full host tests, userspace and required MWAITX/AUTO/masked
service profiles passed; Doxygen reported no warnings. These are functional KVM
results, not physical N100
qualification or a speed claim; final controls and attribution belong to V16.6.
Evidence: `build/v16-5-nvme-matrix/` and the ordinary filesystem/power fixture logs.


## V16.6: final cache ownership and qualification

Physical ownership is indexed once per physical page, retaining sector masks and
logical offsets for partial neighbors. The obsolete promotion parameter is gone.
The shared pipeline defaults remain 64-page read and 128-page writeback windows,
with up to four in-flight requests; device geometry independently caps commands.
The runtime controls in `vm-cache.md` remain available for comparisons.

Final profiling-disabled controls used two vCPUs pinned to 9950X CPUs 1/2, helpers
0/8/16/24, 1-GiB RAM, 4-KiB ext2 and QEMU NVMe with host cache=writeback. VMs ran
sequentially without builds/stress. Both controls passed exact persisted bytes,
clean e2fsck and affinity checks; their profiling snapshots contain zero rows.
These are single emulator samples, not native SSD throughput or confidence intervals.

| Operation | V16.3, 160 MiB | Final, 160 MiB | V16.3, 4 GiB | Final, 4 GiB |
| --- | ---: | ---: | ---: | ---: |
| Create + fsync | 0.274772 s | 0.253330 s | 7.239024 s | 6.601194 s |
| Overwrite + fsync | 0.202083 s | 0.162951 s | 5.236447 s | 4.235157 s |
| First read-only pass | 0.155819 s | 0.130075 s | 4.025112 s | 3.895737 s |

The separate 4-GiB unlink took 0.215277 s. Relative to V15.7's NVMe controls,
create/overwrite/read-only fell by about 46%/64%/36%. First read-only means the
first unverified read phase after the fixture's two verification passes, not a
cold host-cache measurement. The final overwrite read-only pass took 4.302572 s;
there is still variability and a substantial peer gap.

### Detailed attribution

The separate 4-GiB profile passed byte/fsck checks with `invalid=0`. Overwrite
commands averaged 240 KiB, with submission-sampled depths 1.32/1.34 and peak three
on the two queues. Larger commands carry more bytes in flight than the previous
63-KiB commands, but this is not evidence of full queue utilization. Read-only
commands averaged about 84 KiB and depth approximately one.

First read-only recorded 47 managed allocations and 104 shootdowns; overwrite
recorded 71/185. These costs are now small, compared with V15.7's repeated
per-operation mappings. Overwrite retained 133,171 mapping walks and 2,363,383
allocation validations; their exclusive CPU costs were about 0.041/0.116 s.
The NVMe lock scope consumed about 0.011 s, and owned-RAM NVMe copies 0.127 s.

Remaining CPU costs concentrate in canonical page transitions: overwrite
reservation/retirement consumed about 0.705/0.628 s exclusive CPU, while first
read-only fill/retirement consumed 0.831/0.714 s. Each streamed page still crosses
individual cache, reverse-map and physical-alias retirement boundaries. Grouping
the ownership index alone does not eliminate those transitions, and its isolated
speed contribution was not measured. Future work should batch those generic VM
transitions and improve sustained read overlap, rather than assume NVMe queue
locking or SIMD copies explain the remaining gap. Nested CPU/wall scopes overlap
and must not be added indiscriminately.

### Functional coverage

Full host tests and zero-warning Doxygen passed. Live coverage includes indexed
1/2/4-KiB ext2 over AHCI/NVMe, FAT32, userspace, required MWAITX/AUTO/masked service
execution, USB shells and multi-unit NIC restart on both IOMMU profiles. A live
partition test verifies inactive overlap refusal, disjoint subpage publication,
physical routing and independent retirement on BIOS/AMD and UEFI/Intel. The
32-page residency workload passed concurrent I/O, 160-MiB operations and offline
persistence/fsck. An abrupt unsynchronized stop preserved synchronized baseline
bytes before and after fsck repair. Earlier V16.5 fault and power checks cover
the same final driver/IRQ implementation.

Evidence: `build/v16-6-nvme-{control-160,control-4096,deep-4096,pressure-160}` and
the ordinary functional fixture directories. Commands, image hashes,
affinity, serial, profile/cache counters and offline checks are retained; verified
large images and traces can be reduced to hashes and compact summaries. The N100
was not rebooted for V16; older physical results do not qualify the new queues.

A profiling-disabled 160-MiB tuning control set `vm.read_inflight=1`,
`vm.write_inflight=1`, `vm.readahead_pages=16` and `vm.writeback_pages=16`. Its
create/overwrite/read-only times were 0.746971/0.256884/0.167866 s, versus the
defaults' 0.253330/0.162951/0.130075 s. This supports retaining the wider defaults
for this workload, but changes several controls together and is not an isolated
per-knob or statistical result. Evidence: `build/v16-6-nvme-serial-160/`.


### Fresh peer controls

The same pinned NVMe fixtures, 1-GiB guest memory, 4-KiB ext2 geometry and fsbench
source were rerun sequentially after Tunix. All passed exact bytes, clean e2fsck
and affinity checks. Linux uses the retained checksum-pinned 7.2.13 kernel build;
FreeBSD uses 15.0-RELEASE.

| 4-GiB operation | Final Tunix | Linux ext2 | Linux ext4 on ext2 | FreeBSD ext2fs |
| --- | ---: | ---: | ---: | ---: |
| Create + fsync | 6.601194 s | 1.185872 s | 1.157441 s | 2.750186 s |
| Overwrite + fsync | 4.235157 s | 1.093403 s | 1.075823 s | 3.020204 s |
| First read-only pass | 3.895737 s | 0.866436 s | 0.811866 s | 3.021319 s |
| Separate unlink | 0.215277 s | 0.037933 s | 0.034589 s | 0.120747 s |

Tunix remains approximately 5.6x/3.9x/4.5x slower than Linux ext2 on the three
streaming operations. V16 removes the dominant temporary-mapping behavior and
establishes common range/canonical/completion interfaces; it does not close the
peer performance gap. OS cache policies, compiler/libc choices, guest startup and
flush/FUA behavior differ. Linux uses translated AMD-Vi domains; FreeBSD does not
attach its IOMMU driver in this fixture, so protection coverage is not equivalent.
The host can cache all backing files; none of these numbers represents native SSD
performance. Evidence: `build/v16-6-{linux-ext2,linux-ext4,freebsd-ext2}-nvme-4096/`.

Whole-workload QEMU traces observed peak outstanding requests of 3 for the Tunix
control, 115 for Linux ext2, 61 for Linux ext4-on-ext2 and 31 for FreeBSD. All
summaries had zero unmatched completions or duplicate submissions. These peaks
span startup and every operation; they are not phase-local utilization or physical
latency measurements. The small Tunix window remains a limit on overlap.


## Batched canonical page transitions

Replacement admission/publication, physical ownership and contiguous retirement
now share bounded transitions; file-mapping revocation batches shootdowns before
releasing frames. See [VM/cache contracts](vm-cache.md#batched-page-transitions).
The completion-driven I/O window and driver queue policy are unchanged.

The profiling-disabled 4-GiB control used the V16.6 fixture: two vCPUs on 9950X
CPUs 1/2, helpers 0/8/16/24, 1-GiB guest RAM, 4-KiB ext2, NVMe and host
cache=writeback. Runs were sequential without builds/stress. It passed persisted
bytes, clean fsck and affinity validation, with zero profiling rows.
These are individual emulator samples; the V16.6 comparison is retained evidence,
not a new alternating A/B series or native SSD measurement.

| 4-GiB operation | V16.6 | Batched | Time reduction |
| --- | ---: | ---: | ---: |
| Create + fsync | 6.601194 s | 5.612196 s | 15% |
| Overwrite + fsync | 4.235157 s | 3.399104 s | 20% |
| First read-only pass | 3.895737 s | 2.585197 s | 34% |
| Separate unlink | 0.215277 s | 0.214529 s | Essentially unchanged |

The second read-only pass took 2.580796 s. Against the retained Linux ext2 samples,
create/overwrite/read-only remain about 4.7x/3.1x/3.0x slower; against FreeBSD
ext2fs, about 2.0x/1.1x/0.86x. The earlier differences in OS cache policy,
compiler/libc and IOMMU coverage still apply. Peers were not rerun here.

The initial batching experiment reduced write retirement to 32-page groups but
left speculative read retirement scalar; read-only took 3.183152 s. Its profile
exposed that gap. The final implementation groups speculative admission too and
ages a bounded demand-reclaim lookahead without evicting hot neighbors. A live
regression verifies second-chance behavior and subsequent grouped retirement.

Final evidence: `build/page-batch-final-nvme-control-4096/`. Initial experiments
are in `build/page-batch-nvme-*`. Compact evidence retains launch, affinity,
hashes, serial output, counters and offline checks.


### Attribution and remaining limits

The final diagnostic run passed persistence/fsck with `invalid=0`. Its image
matches the control (SHA-256
`9069aa714a31b04656e864e85e0e5152a49ad585c4abbbbe56ccd18e58503e16`).
Exclusive CPU scopes, not instrumented wall times, give the following attribution:

| 4-GiB phase | V16.6 calls | Batched calls | V16.6 exclusive CPU | Batched exclusive CPU |
| --- | ---: | ---: | ---: | ---: |
| Overwrite reservation | 65,536 | 65,536 | 0.704519 s | 0.286991 s |
| Overwrite retirement | 1,048,576 | 32,768 | 0.628261 s | 0.140947 s |
| First read retirement | 1,048,775 | 32,961 | 0.714181 s | 0.120404 s |
| First read fill | 48,809 | 58,315 | 0.830820 s | 0.734728 s |

Retirement now usually covers 32 pages per call. Fill counts and geometry vary:
first read commands averaged 71 KiB, with submission-sampled depth 1.00 and peak
two; overwrite averaged 240 KiB, depth 1.25 and peak three. This change reduces
transition CPU work; it does not establish sustained deep I/O overlap. The
remaining fill work, short read commands and callback-held I/O lifetime are
still candidates for the separate asynchronous-window work.

Creation recorded 15,485 managed allocations and 34,589 shootdowns, versus
1,400/1,516 previously; their exclusive CPU time increased to 0.055/0.115 s.
Overwrite (82/218) and first read (56/118) remain low. The creation-only turnover
increase is retained as a follow-up observation, not hidden by the faster total
or attributed to a specific cause without further measurement.

Evidence: `build/page-batch-final-nvme-deep-4096/`.


The same final image with `vm.page_batch_pages=1` took 6.317658/4.054589/3.203711 s
for create/overwrite/first read, versus 5.612196/3.399104/2.585197 s at 32. Both
passed persistence/fsck. This isolates reservation/retirement granularity, not
all batching: ownership, publication, read-index selection and PTE revocation
remain grouped at either setting. The 160-MiB run with only 32 resident pages
also passed concurrent I/O, persisted bytes and clean fsck. Evidence:
`build/page-batch-final-nvme-{scalar-4096,pressure-160}/`.

Functional validation includes full host tests, live userspace/cache rollback,
ordered publication, pin refusal and aging tests; BIOS/UEFI partition ownership;
indexed 1/2/4-KiB ext2 and FAT32; required MWAITX/AUTO/masked service waits;
mixed writable-root power-off and unsynchronized-stop recovery. The targeted
userspace/partition/filesystem checks and low-residency run were repeated after
the speculative-retirement refinement. Doxygen builds without warnings.
No new physical N100 qualification is claimed.

## Persistent cache I/O overlap

The follow-up uses the same synchronous/asynchronous block-window state machine
for retained read tickets and versioned write snapshots. It preserves explicit
sync/fence semantics. Runtime `vm.read_ahead_windows` and
`vm.write_ahead_windows` permit same-image controls; zero selects the previous
worker/background paths. See [VM/cache ownership](vm-cache.md#persistent-io-windows).

Final NVMe runs use two KVM vCPUs pinned to 1/2 on the 9950X, helpers
0/8/16/24, one VM at a time with no concurrent builds. Timings below are individual
observations, not confidence intervals. Profiling-disabled controls retain trace,
affinity and persistence checks; instrumented CPU/depth runs are separate.

An initial read-window experiment regressed because it refilled only the pages
consumed by each small application read, shrinking requests to 64 KiB. Full-window
refill corrected that. The idle collector also prevents completed driver tickets
from remaining held when an application stops reading. Rejected speculative work
falls back to demand I/O, with no reserved-credit consumption.

The read-only intermediate profile (`build/overlap-v2-deep-4096/`) reduced first-read
commands from 59,406 to 18,507 and raised mean request size from 71 to 227 KiB.
Submission-sampled depth rose only from 1.00 to 1.14: larger commands and overlap
with application execution mattered more than deep queueing. Its apparent
`file_fill` CPU reduction partly moved preparation into `file_copy`; it must not
be reported as an equivalent reduction in total CPU. The final profiler adds
explicit `file_read_prepare`, `file_write_prepare` and `file_write_complete` scopes.

### Final same-image controls (4 GiB)

| Configuration | Create + fsync | Overwrite + fsync | First read-only | Second read-only | Unlink |
| --- | ---: | ---: | ---: | ---: | ---: |
| Read/write overlap (defaults) | 4.603513 s | 3.465416 s | 2.265692 s | 2.281770 s | 0.212848 s |
| Write overlap off, read overlap on | 5.597502 s | 3.406447 s | 2.281885 s | 2.288329 s | 0.212754 s |
| Both overlap paths off | 5.583294 s | 3.394302 s | 2.483946 s | 2.551793 s | 0.212053 s |

Defaults reduced create+sync wall time by about 18% and first-read wall time by
about 9% against the fully disabled control. Overwrite was about 2% slower;
these measurements do not establish a uniform write speedup. Creation application
CPU stayed near 4.00–4.07 s, consistent with overlapping waits rather than removing
that computation. Application read CPU is not total read CPU: worker-path work
runs on another thread, whereas the new path prepares windows in the caller.

Evidence: `build/overlap-final-{control,writeoff,bothoff}-4096/`. All passed exact
persisted-byte verification and clean fsck. Each directory retains command,
affinity, sysctl, serial, counter/profile and trace-summary evidence; large images
and traces were removed after verification, with hashes recorded.

### Detailed profile and remaining costs

`build/overlap-final-deep-4096/` reports zero invalid accounting samples. The
first-read bank issued 18,506 commands averaging 227 KiB; depth sampled at
submission averaged 1.13, peaking at four. This remains a shallow workload despite
the ability to keep windows outstanding. Read preparation accounts for 0.773 s
exclusive CPU, versus 0.192 s in collection/fill and 0.186 s in file copying.
The next read-side opportunity is cheaper reservation/preparation and retirement,
not simply increasing queue limits.

The overwrite bank issued 17,483 commands, averaging 240 KiB and sampled depth
1.08. Snapshot preparation and completion cost 0.218/0.290 s exclusive CPU.
This explains why asynchronous ownership alone does not promise faster
CPU-limited overwrites. The create-plus-verification bank issued 57,699 commands;
its 5,492 page allocations and 13,331 shootdowns are low-cost (0.008/0.032 s
exclusive CPU) relative to mutation/preparation. That bank includes verification
reads: its totals must not be labelled pure creation cost. Asynchronous request
latencies and nested scope wall times overlap and must not be summed as elapsed
benchmark time.

Validation also passed the full host suite; live cache/read cancellation,
write-version/redirty and pressure-progress tests; indexed ext2 with 1/2/4-KiB
blocks; FAT32; mixed-device clean shutdown; unsynchronized-stop recovery; and
required MWAITX, AUTO and masked service-wait profiles. The MWAITX profile recorded
hardware helper execution with zero PAUSE fallback. The 160-MiB run constrained
to 32 resident pages passed persisted bytes and fsck, exercising fallback rather
than oversized pending windows. Doxygen built without warnings. No additional
physical N100 qualification is claimed.

After the pressure-progress accounting correction, the final default repeat
(`build/overlap-final-recheck-4096/`) passed persistence/fsck with create+fsync
4.563062 s, overwrite+fsync 3.465705 s, reads 2.287844/2.263362 s and unlink
0.212976 s. This is consistent with the earlier controls; it is not an additional
disabled-path measurement. The accounting regression test verifies that a drain
which cleans the entire pending snapshot reports progress even with no remaining
synchronous write batch.

## Follow-up stage 1: read destination initialization

Allocated extents now initialize private read destinations through successful I/O;
only sparse holes are precleared, with allocated EOF tails cleared afterward.
The same-image `vm.read_zero_full=1` control retains the old full-page byte loop.
No partially filled or failed window is published.

Sequential pinned 4-GiB NVMe controls (`build/storage-followup-s1-{default,zero-full}/`):

| Mode | Create + fsync | Overwrite + fsync | First read | Second read |
| --- | ---: | ---: | ---: | ---: |
| Hole-only initialization | 4.579595 s | 3.448629 s | 1.876606 s | 1.853078 s |
| Full-page prezeroing | 4.578837 s | 3.445471 s | 2.275032 s | 2.264108 s |

Reads improved approximately 18%; write results were essentially unchanged. Both
passed exact persisted bytes and clean fsck. The separate deep run has zero
invalid profile samples: first-read preparation dropped from 0.773 to 0.373 s
exclusive CPU against the previous overlap profile. Collection/fill increased
from 0.192 to 0.251 s; some first-touch cost moves there, so preparation savings
alone overstate the net CPU improvement. Compact evidence and artifact hashes are
retained under `build/storage-followup-s1-deep/`.

Stage-1 validation passed full host tests, all 256 sparse-sector masks with
boundary canaries, live cache cancellation/publication and tuning checks, indexed
1-KiB BIOS/4-KiB UEFI ext2 and UEFI FAT32 persistence/fsck. EOF, sparse writes and
failed preparations remain covered by those production filesystem fixtures.

## Follow-up stage 2: ext2 preparation

Private directory-proof tables now remember when they are empty, avoiding repeated
64-slot clears during ordinary edits. A borrowed workspace is still cleared on
entry, and publishing a proof re-enables withdrawal before the next mutation.
Full-block regular writes also initialize fresh allocation buffers directly;
partial writes and metadata allocations keep zero initialization. A late failure
still discards the entire unpublished edit.

Sequential pinned NVMe 4-GiB results (`build/storage-followup-s2-default/`):
create+fsync 3.704430 s, overwrite+fsync 3.443469 s, first/second reads
1.855285/1.887029 s, unlink 0.157305 s. Against stage 1, creation improved about
19% and unlink about 27%; overwrite/read results were essentially unchanged.
Creation application CPU fell from 4.000 to 3.121 s. The separate instrumented
create-plus-verification bank reports mutation exclusive CPU 0.579 s versus
1.401 s and staging 0.470 s versus 0.550 s; validation remains about 0.314 s.
These timings are not additive wall-clock savings. The deep profile recorded no
invalid samples (`build/storage-followup-s2-deep/`).

Host mutation/index/concurrency tests and indexed 1/2/4-KiB production filesystem
checks passed. Additional tests poison reused scratch, verify complete fresh
replacement and partial-allocation gaps, and reject late failed preparation
without publishing its data or allocation changes. Both benchmark runs verify
persisted bytes and fsck independently; compact evidence is retained.

## Follow-up stage 3: completion transitions

Writeback completion now locks only affected cache shards, and retires version
checks/pins in bounded groups. Read-window pin release uses the same grouped
transition. `vm.io_completion_pages` selects 1–64 pages (default 32); the scalar
control retains affected-shard locking, so it does not disable the entire change.
Immutable snapshot copying and version-matched cleaning remain unchanged.

Sequential pinned NVMe 4-GiB results:

| Completion group | Create + fsync | Overwrite + fsync | First read | Second read |
| --- | ---: | ---: | ---: | ---: |
| 32 pages | 3.513593 s | 3.229322 s | 1.850559 s | 1.820962 s |
| 1 page | 3.536592 s | 3.242054 s | 1.840406 s | 1.863033 s |

Evidence: `build/storage-followup-s3-{default,scalar}/`. Both verify persisted
bytes and clean fsck. Against stage 2, overwrite improved about 6%; the incremental
batch-size difference here is below 1%, too small to establish a separate gain.
Affected-shard locking is present in both new controls. These are individual
samples, not confidence intervals. No snapshot copy has been removed.

The separate deep profile (`build/storage-followup-s3-deep/`, zero invalid
samples) reduces overwrite completion exclusive CPU from 0.289 to 0.111 s;
snapshot preparation stays at 0.215 s. Full host tests and live userspace/cache
checks passed, including version-preserving redirty, refused admission, detached
progress and pin retirement with limits 1, 3 and 64. The final qualification
matrix below covers filesystem and service regressions across all stages.

## Independent-stream scaling

`fsbench PREFIX MiB parallel N` starts 1–4 child processes behind a readiness/start
pipe barrier. Each exclusively creates `PREFIX.0`, `PREFIX.1`, etc.; existing files
are never replaced. The parent joins every child and reports success only if all
complete file fsync, two full content-verification passes and parent-directory
sync. `mixed_ns` starts at barrier release and includes these operations plus
final child retirement; it is **not** pure write bandwidth. Individual child
operation records may interleave and do not identify a global phase boundary.

The QEMU fixture keeps total bytes constant across stream counts:

```sh
make benchmark-storage STORAGE_BENCH_TRANSPORT=nvme STORAGE_BENCH_LARGE=1024 \
  STORAGE_BENCH_STREAMS=2 STORAGE_BENCH_VCPU_PINS=1,2 \
  STORAGE_BENCH_HELPER_CPUS=0,8,16,24 \
  STORAGE_BENCH_SYSCTL=vm.domain_profile=1
```

Use `STORAGE_BENCH_STREAMS=1` for the single-stream control and vCPU pins `1,9`
for split LLC on the 9950X. Reselect CPUs on other hosts. Guests remain two-vCPU,
1-GiB; helpers have separate allowed CPUs, with affinity checked before/after.
The fixture verifies every exported byte and runs offline fsck. Sequential phase
profiling/crash modes cannot be combined with streams. The default sequential
fixture is unchanged. Run VMs sequentially, with no concurrent builds/stress.

Two sequential repeats on the 9950X (1 GiB total, default cache/window bounds):

| Host vCPU placement | One stream, mixed seconds | Two streams, mixed seconds | Two-stream accumulated domain wait |
| --- | ---: | ---: | ---: |
| Same LLC, 1/2 | 3.052 / 3.040 | 2.685 / 2.755 | 0.229 / 0.242 s |
| Split LLC, 1/9 | 3.321 / 3.328 | 3.375 / 3.317 | 0.349 / 0.344 s |

All eight runs passed persisted-byte verification, fsck and affinity checks;
evidence is in `build/storage-followup-s4-{same,split}-{1,2}-r{1,2}/` and
`build/storage-followup-scaling.json`. Shared readers peaked at two for two
streams, while simultaneous ext2 publication remained one in these samples.
Same-LLC overlap improves this mixed workload 9–12%; split-LLC improvement is
not established. Domain wait is accumulated across contenders, not an additive
wall-time component. Guest tasks retain normal scheduler placement; only host
vCPU/helper affinity is constrained. Two repeats are not a statistical study.

Queue/locking policy is unchanged: these results do not demonstrate that more
queue credits would help. They identify cross-LLC coordination and filesystem
publication as candidates for a focused contention profile before further
sharding. They do not establish which cache line or critical section dominates.
Host ASan/UBSan tests cover existing sequential modes plus parallel barriers,
exact contents, child failure, refused overwrite and stream-count bounds.

## Follow-up stage 5: qualification and peer refresh

The final code passed full host tests, live userspace/cache/tuning tests, indexed
1/2/4-KiB ext2 (BIOS/UEFI, AMD/Intel IOMMUs), UEFI FAT32, mixed NVMe disk-root
power control, abrupt-stop recovery, and required MWAITX/AUTO/masked service
execution. Required MWAITX recorded 1,790 worker and 3,086 dispatcher hardware
attempts, with zero PAUSE fallback; combined event waits recorded 24,657 hardware
attempts, also with zero PAUSE fallback. Doxygen built without warnings.
`build/storage-followup-validation.json` retains test markers and transcript hashes.

The 160-MiB constrained-cache run (`vm.file_cache_pages=32`) passed all data and
fsck checks. A same-image 4-GiB `vm.write_ahead_windows=0` control took 4.721068 s
for create+fsync, 3.329318 s for overwrite+fsync and 1.848609/1.858746 s for reads.
This disables persistent write windows only; ordinary worker, pressure and sync
writeback remain enabled. Evidence: `build/storage-followup-s5-{pressure,writeoff}/`.

Fresh upstream comparisons use the same current fsbench source, two pinned vCPUs
(1/2), helpers 0/8/16/24, 1-GiB RAM, QEMU NVMe, 4-KiB ext2 and host writeback
caching. VMs ran sequentially without concurrent builds. Linux uses the separate
built-in ext2 driver in the checksum-pinned 7.2.13 kernel; FreeBSD uses 15.0-RELEASE
ext2fs. Every run includes independent persisted-byte and fsck checks. Compiler,
libc, cache budgets and fence policies still differ; these are emulator samples,
not native SSD limits or confidence intervals. Evidence resides in
`build/storage-followup-s5-{default,linux,freebsd}/`.

| Final 4-GiB sample | Create + fsync | Overwrite + fsync | First read | Second read |
| --- | ---: | ---: | ---: | ---: |
| Tunix | 3.496509 s | 3.224373 s | 1.827103 s | 1.841097 s |
| Linux ext2 | 1.198053 s | 1.085811 s | 0.893586 s | 0.886544 s |
| FreeBSD ext2fs | 2.745628 s | 3.029292 s | 2.998551 s | 2.999957 s |

Against the previous overlap baseline, Tunix creation is about 23% faster,
overwrite 7% faster and reads about 20% faster. Linux remains roughly 2.9 times
faster for creation, 3.0 times for overwrite and 2.0 times for reads. These
follow-ups reduce costs but do not establish parity with Linux. The measured
cross-LLC coordination limit merits targeted contention attribution before new
locking or queue policy. AHCI NCQ, a userspace async-I/O API and mapped-only
asynchronous admission remain separate extensions, not unfinished parts of
these five follow-up stages.

The physical N100 also passed a 4-GiB create/overwrite/read-verification workload,
clean reboot and independent Linux verification of every persisted byte, followed
by clean fsck. Its current boot log has no error/panic records. See
[N100 qualification](n100-hardware.md#canonical-cache-io-follow-up-qualification-2026-11-07)
for native timings and log provenance. Native hardware results are separate from
the matched VM comparisons. Large fixtures, traces, captures and transfer staging
were retired after retaining compact results and hashes.
