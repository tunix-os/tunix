# Storage-only measurements

`fsbench NEW_FILE MiB [overwrite]` creates a fresh file exclusively (1 through 4096 MiB),
writes a deterministic offset-dependent pattern in 64-KiB calls, fsyncs, and
reads/verifies every byte twice. It retains the file even on failure for diagnosis.
Existing files are never opened for modification. The optional `overwrite`
argument adds a second write/fsync/read cycle to the file this invocation created,
using a different byte pattern. `write_ns` includes pattern generation;
`durable_ns` includes final fsync. `read_verify_ns` includes validation CPU time.
Pass numbers do not assert cold/warm residency. Small cache-resident cases and
files larger than cache must be distinguished when interpreting results.

`make -j32 benchmark-storage IOMMU_TEST_VENDOR=amd` uses disposable ext2 root
images, two sequential 8-MiB files, a 2-MiB create/overwrite case, two concurrent
2-MiB files, exact offline readback and e2fsck. The 9950X
fixture pins vCPUs 1/2 and helpers 0/8/16/24; it is not portable to the N100's CPU
numbering. Run without concurrent builds/stress or other performance VMs. Override
`STORAGE_BENCH_OUTPUT` to preserve each result. `STORAGE_BENCH_TRANSPORT=nvme`
selects NVMe and passes the matching root-transport selection to the image build.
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
