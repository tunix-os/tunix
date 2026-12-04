# Investigating the 4-GiB performance gap

This historical post-V14 investigation separates application work, cache preparation,
writeback, transport and persistence costs. V13/V14 is committed as `4a1355d`.
The comparison uses the same fsbench source and 4-GiB deterministic file on
5-GiB ext2 images, 4-KiB filesystem blocks, 1-GiB guest RAM, QEMU AHCI with
host `cache=writeback`, and two vCPUs pinned to 9950X CPUs 1/2. Helpers use
0/8/16/24. Runs are sequential without concurrent builds or stress.

Subsequent work replaced per-edit persistence with buffered publication, added
canonical replacement pages, merged I/O, reusable scratch and persistent read/write
windows. Current measurements and limits are in
[the final qualification report](storage-benchmark.md#follow-up-stage-5-qualification-and-peer-refresh).
The traces and timings below describe the earlier implementation.

## Measurements

`fsbench NEW_FILE 4096 profile` measures creation, two verified reads, one read
without byte verification, then overwrite and the same three reads. It reports
process user/kernel CPU time separately. Final bytes and filesystem consistency
are checked independently after the VM stops. These are individual diagnostic
runs, not statistical performance guarantees.

| System/profile | Create + fsync | Overwrite + fsync | Read without verification, first phase |
| --- | ---: | ---: | ---: |
| Tunix V14 baseline | 28.043 s | 82.596 s | 7.490 s |
| Tunix batched preparation and RAM copies | 24.982 s | 51.029 s | 6.058 s |
| Linux normal AHCI | 1.000 s | 0.765 s | 0.261 s |
| Linux no NCQ, 64-KiB requests/readahead | 1.469 s | 1.193 s | 0.997 s |
| FreeBSD 15 ext2fs | 2.729 s | 3.032 s | 2.990 s |

Linux uses its ext4 compatibility driver on an ext2-format disk, not extents or
a journal. The recorded kernel is 7.2.13. Compilers, libc, cache policy and
persistence behavior differ. Guest RAM is smaller than the file, but host RAM
can cache the entire disk: these results are not native SSD throughput or
power-loss durability qualification.

| Tunix phase | V14 user CPU | V14 kernel CPU | Patched kernel CPU |
| --- | ---: | ---: | ---: |
| Create | 0.572 s | 13.945 s | 11.784 s |
| Overwrite | 0.577 s | 21.765 s | 17.977 s |

Patched overwrite used 0.573 s of user CPU. Pattern generation accounted for little of the gap. The difference between wall time and process CPU includes device waits, scheduler waits and work on other kernel threads.

Verified reads also include substantial application CPU. Do not subtract their
wall time from unverified reads as an exact verification cost: I/O overlap
changes. FreeBSD's verified and unverified passes both took about three seconds.

## Causes confirmed in source and traces

| Bottleneck in the V14 build | Evidence and effect |
| --- | --- |
| Read before full overwrite | `file_pages::Source::prepare_write` fetched the old canonical page even for a full replacement. Warming ranges merged these reads while preserving demand fallback. ATA reads fell from 1,585,933 to 602,709 across the entire workload, including small cases, two large creations and one large overwrite. |
| Single-page canonical writeback | `Source::initialize` supplied `cache.write` alone. Each `write_page` submitted one 4-KiB extent. Newly allocated data could use the physical cache's merged `write_pages` callback. This asymmetry contributed to the overwrite penalty. |
| Scalar payload copies | The patch used the GPR-only, capability-selected RAM-copy helper for AHCI staging and physical-cache gather/scatter. MMIO, user copies and staging ownership retained their existing rules. |
| Serialized transport | Tunix had one non-NCQ command per port, 64-KiB requests, fixed DMA backing and a BSP worker. Raising software queue depth alone could not overlap hardware commands. |
| Frequent data and metadata publication | Fresh ext2 writes used 16-block edits with separate data and reachability rounds. Bounded cache fences and dirty-source retirement also issued flushes. The patch barely changed total writes (1,711,893 to 1,711,861) or flushes (329,305 to 329,274). |

**Linux control.** Normal Linux used queue depth 32, a 4,096-KiB request ceiling and 8,192-KiB readahead. Traces reached 4,096 KiB. The depth-one control disabled NCQ and set both size limits to 64 KiB. It still outran Tunix, but changing all three settings together cannot isolate NCQ's contribution.

**Persistence comparison.** Linux issued 16 flushes and FreeBSD one in the captured workload. Identical `fsync` calls, correct final bytes and a clean offline `e2fsck` do not establish identical device-cache persistence policies. The two Tunix runs used the same policy.

NCQ data commands bypass QEMU's `ide_bus_exec_cmd` event. Peer traces therefore
also enable `execute_ncq_command_read`, `execute_ncq_command_write` and
`ncq_finish`; an absence of legacy data commands is not an absence of I/O.

## Upstream techniques and resulting changes

The relevant upstream pattern is to avoid fetching old contents for fully
covered blocks and to aggregate dirty-buffer I/O. Linux's reference
[buffer preparation](https://github.com/torvalds/linux/blob/v6.18/fs/buffer.c)
reads an old nonresident block when the write only covers part of it. Its
[non-journal ext4 fsync](https://github.com/torvalds/linux/blob/v6.18/fs/ext4/fsync.c)
performs buffer synchronization and a final device flush when required.
FreeBSD's [ext2 write path](https://github.com/freebsd/freebsd-src/blob/releng/15.0/sys/fs/ext2fs/ext2_vnops.c)
uses clustered/asynchronous or delayed buffer writes, while its
[indirect-block allocation path](https://github.com/freebsd/freebsd-src/blob/releng/15.0/sys/fs/ext2fs/ext2_balloc.c)
can obtain an existing full-overwrite data buffer without reading it.
These are reference techniques, not imported implementations or proof of equal
crash semantics. Linux v6.18 is a source reference, not the measured kernel.

These findings led to the implemented [VM/cache architecture](vm-cache.md):
merged completion-driven requests, no-read full-block replacement, canonical
publication under memory pressure and explicit synchronization separated from
ordinary writeback. NVMe now uses sharded queues and larger commands; AHCI NCQ
remains a separate extension. [Synchronization semantics](filesystem-sync.md)
describe selective inode closure and the accepted unjournaled crash limitations.
The current design preserves in-memory ownership and permissions without retaining
the per-edit persistence cost measured here.

## Reproduction and validation

Use `STORAGE_BENCH_LARGE=4096 STORAGE_BENCH_PROFILE=1` with
`benchmark-storage`, `benchmark-storage-linux` or `benchmark-storage-freebsd`.
Add `STORAGE_PEER_SERIAL=1` to the Linux target for the restricted transport
control. Preserve separate `STORAGE_BENCH_OUTPUT` / `STORAGE_PEER_OUTPUT`
directories. Each fixture retains serial, launch/affinity evidence, disk image
and independent consistency results. Large profile runs need a longer command
deadline because they add a full overwrite and two unverified read passes.

Evidence from this investigation is under `build/storage-investigate-ahci`,
`build/storage-investigate-batched-copy`, `build/storage-investigate-linux-ncq`,
`build/storage-investigate-linux-serial` and `build/storage-investigate-freebsd`.
Generated evidence is not committed. The safe changes passed the full host
suite, required MWAITX, AUTO and masked-PAUSE service execution, real 4-GiB
byte/fsck checks, indexed
1-KiB ext2 AHCI, FAT32 AHCI and indexed 4-KiB ext2 NVMe write/readback fixtures.
The AHCI fault matrix also passed timeout, I/O/fence failure, IOMMU containment
and group-refusal checks. A boot self-test checks merged preparation and
refused-range demand fallback.
