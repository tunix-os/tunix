# Storage-only measurements

Use the [ext4 comparison](ext4-validation.md) for the current image default.
The [ext2 qualification](#follow-up-stage-5-qualification-and-peer-refresh)
and earlier entries record their own configurations and dates.

`fsbench NEW_FILE MiB` takes a positive size in MiB. It creates a fresh file,
writes a deterministic offset-dependent pattern in 64 KiB calls, calls
`fsync` and verifies every byte twice. It syncs the parent directory after
namespace changes and the file after truncate, outside the operation timings.
Each 512-byte record ends with its absolute 64-bit byte offset, masked
along with the payload on overwrite. This detects swapped sectors and
offset wrap. Regenerate files made before these tags when using `read`.
Failed runs leave the output in place for diagnosis.

| Optional mode | Work measured |
| --- | --- |
| `read` | Open an existing pattern file for two verification passes. |
| `overwrite` or `profile` | Overwrite with a different pattern, sync and verify again. Profiling adds CPU breakdowns and an unverified third read per phase. |
| `remove`, `orphan` or `truncate` | Reclaim through unlink, final close or shrinking to zero. |
| `mixed` | Random page writes and reads, mapped access, synchronized appends, metadata operations and alternating mapped stores with `pwrite` on the same file. |
| `parallel N` or `parallel-sync N` | Run N streams with a shared start gate. The latter syncs each 4 KiB write. The direct command takes MiB **per stream**. |

Sequential I/O uses signed 64-bit file offsets. Mixed and parallel-sync
workloads also use 32-bit page indices. Choose sizes that fit the guest
volume and host scratch space. Worker creation respects the process limit.
Existing files are never opened for modification.

See [the original 4 GiB investigation](storage-gap.md) for historical
results and controls.

`write_ns` includes pattern generation.
`durable_ns` includes final fsync. `read_verify_ns` includes validation CPU time.
Pass numbers do not assert cold/warm residency. Small cache-resident cases and
files larger than cache must be distinguished when interpreting results.

## Running the storage benchmark

`make -j32 benchmark-storage IOMMU_TEST_VENDOR=amd` uses disposable ext4 root
images, two sequential 8-MiB files, three paired read-only runs on those files,
a 2-MiB create/overwrite case, two concurrent
2-MiB files, exact offline readback and e2fsck. The 9950X
fixture pins vCPUs 1/2 and helpers 0/8/16/24. Check the topology before
reusing these numbers on another host. Run without concurrent builds/stress or other performance VMs. Override
`STORAGE_BENCH_OUTPUT` to preserve each result.

For the [ext4 matrix](ext4-validation.md), set `ROOT_OPTIONS` to choose a
data mode or `ROOT_FS=ext2` to compare the older filesystem. For a matching
Linux guest, select both the image format and the Linux filesystem driver.
Set `STORAGE_PEER_DATA` to `ordered`, `writeback` or `journal`. FreeBSD uses ext2.

The Linux comparison and `test-ext4-linux` build an initramfs locally.
Install a static `/bin/busybox`, `cpio`, `modprobe` and the decompressor
for the guest's modules. The benchmark also links the host C++ runtime
statically. The default kernel is `/boot/vmlinuz-$(uname -r)`. The current
user needs read access to this file and its modules. Use
`STORAGE_PEER_KERNEL=/path/to/vmlinuz-VERSION` to select another build.
The filename supplies the module version. If serial, AHCI, SCSI disk,
NVMe and ext4 support are all built in, `STORAGE_PEER_BUILTIN=1` skips
module discovery. Linux must support fast commits for the replay test.

```sh
make -j32 benchmark-storage-linux STORAGE_PEER_FORMAT=ext4 STORAGE_PEER_FS=ext4 \
  STORAGE_PEER_DATA=ordered STORAGE_BENCH_TRANSPORT=nvme STORAGE_BENCH_LARGE=512
```

| Setting | Workload |
| --- | --- |
| `STORAGE_BENCH_MIXED=1` | Include random, mapped, metadata and synchronization workloads. |
| `STORAGE_BENCH_STREAMS=N` | Divide `STORAGE_BENCH_LARGE` MiB evenly across N concurrent streams. |
| `STORAGE_BENCH_SYNC4K=1` | Sync each 4 KiB edit in the concurrent stream test. |
| `STORAGE_BENCH_VOLUME_MIB=N` | Set a common minimum filesystem size on both guests. Compare the reported block counts and journal sizes. Small fast logs require more frequent full commits. |
| `STORAGE_BENCH_MEMORY_MIB=N` | Override guest RAM. Use small values only for deliberate pressure. |
| `STORAGE_BENCH_PREALLOC=1` | Back guest RAM at launch to exclude host first-touch cost. |

`STORAGE_BENCH_TRANSPORT=nvme`
selects NVMe and passes the matching root-transport selection to the image build.
`STORAGE_BENCH_LARGE=160` adds a 160-MiB file and expands the disposable
root image, exercising allocation beyond one block group. The builder sizes
the volume from the installed payload and the simultaneous working set.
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

The initial V0 measurements below established a baseline. The newer
`mixed` workload measures random I/O, mapped access and synchronized
append percentiles separately. Neither mode guarantees a cold cache.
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
