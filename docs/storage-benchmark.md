# Storage-only measurements

The [final qualification and peer comparison](#follow-up-stage-5-qualification-and-peer-refresh)
is the current baseline. Earlier sections retain chronological measurements and
their limits; they do not describe current implementation gaps.

`fsbench NEW_FILE MiB [overwrite|remove|orphan|truncate|read|profile]` creates a fresh file exclusively (1 through 4096 MiB),
writes a deterministic offset-dependent pattern in 64-KiB calls, fsyncs, and
reads/verifies every byte twice. It explicitly synchronizes the parent directory
after namespace changes and the file after truncate, outside the reported
operation timings. It retains the file even on failure for diagnosis.
Existing files are never opened for modification.

`profile` adds overwrite,
per-operation user/kernel CPU accounting and a third read without verification
in each phase. See [the original 4-GiB investigation](storage-gap.md) for historical
results and controls. `read` opens an existing
pattern file read-only and runs two verification passes without writing. The optional `overwrite`
argument adds a second write/fsync/read cycle to the file this invocation created,
using a different byte pattern.

`write_ns` includes pattern generation;
`durable_ns` includes final fsync. `read_verify_ns` includes validation CPU time.
Pass numbers do not assert cold/warm residency. Small cache-resident cases and
files larger than cache must be distinguished when interpreting results.

## Running the storage benchmark

`make -j32 benchmark-storage IOMMU_TEST_VENDOR=amd` uses disposable ext2 root
images, two sequential 8-MiB files, three paired read-only runs on those files,
a 2-MiB create/overwrite case, two concurrent
2-MiB files, exact offline readback and e2fsck. The 9950X
fixture pins vCPUs 1/2 and helpers 0/8/16/24; it is not portable to the N100's CPU
numbering. Run without concurrent builds/stress or other performance VMs. Override
`STORAGE_BENCH_OUTPUT` to preserve each result.

`STORAGE_BENCH_TRANSPORT=nvme`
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

## Baseline results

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

The [storage optimization record](storage-measurements.md) preserves the intermediate Tunix, Linux and FreeBSD runs, layer attribution and independent-stream scaling measurements.

## Follow-up stage 5: qualification and peer refresh

The final code passed full host tests, live userspace/cache/tuning tests, indexed
1/2/4-KiB ext2 (BIOS/UEFI, AMD/Intel IOMMUs), UEFI FAT32, mixed NVMe disk-root
power control, abrupt-stop recovery, and required MWAITX/AUTO/masked service
execution. Required MWAITX recorded 1,790 worker and 3,086 dispatcher hardware
attempts, with zero PAUSE fallback; combined event waits recorded 24,657 hardware
attempts, also with zero PAUSE fallback.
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
