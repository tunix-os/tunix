# Investigating the 4-GiB performance gap

This historical post-V14 investigation separates application work, cache preparation,
writeback, transport and persistence costs. V13/V14 is committed as `4a1355d`.
The comparison uses the same fsbench source and 4-GiB deterministic file on
5-GiB ext2 images, 4-KiB filesystem blocks, 1-GiB guest RAM, QEMU AHCI with
host `cache=writeback`, and two vCPUs pinned to 9950X CPUs 1/2. Helpers use
0/8/16/24. Runs are sequential without concurrent builds or stress.

V15.2 subsequently removed ordinary ext2 per-edit persistence, and V15.3 skips
old-data reads for complete replacements and promotes committed cache bytes.
V15.4/V15.5 add merged writes and completion-only pressure/reclaim. Current
measurements and limits are in
[the completion/writeback report](storage-benchmark.md#v154v155-completion-and-dirty-pressure).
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

For baseline Tunix creation, process user CPU was 0.572 s and kernel CPU
13.945 s. After the changes, kernel CPU was 11.784 s. Baseline overwrite used
0.577 s user and 21.765 s kernel CPU; patched overwrite used 0.573 s and
17.977 s. Pattern generation is therefore not the principal bottleneck.
Wall time minus process CPU includes device waits, scheduler waits and work on
other kernel threads; it cannot be labelled purely media latency.

Verified reads also include substantial application CPU. Do not subtract their
wall time from unverified reads as an exact verification cost: I/O overlap
changes. FreeBSD's verified and unverified passes both took about three seconds.

## Causes confirmed in source and traces

- **Cold overwrite preparation read one page at a time.**
  `file_pages::Source::prepare_write` acquired every old canonical page, even
  when the caller replaces its entire contents. The bounded range-warming
  change merges those reads while preserving old bytes, layout admission and
  the demand fallback. Across the complete benchmark workload, ATA read
  commands fell from 1,585,933 to 602,709. These counts include the small cases,
  two large creations and one large overwrite; they are not per-phase counts.
- **Canonical inode writeback still has only a single-page callback.**
  `Source::initialize` supplies `cache.write` but no `cache.write_pages`.
  Its `write_page` submits individual page extents. The physical block cache
  already supplies the merged callback, so newly allocated data can use larger
  batches while canonical overwrite writes remain 4 KiB. This explains why
  overwrite is substantially worse than fresh creation; subtracting their
  times does not isolate allocation or fence cost.
- **Payload copies used scalar byte loops.** AHCI's owned staging/DMA RAM
  copies and physical-cache gather/scatter now use the existing GPR-only,
  capability-selected RAM-copy helper. This does not change MMIO/user-copy
  handling or remove staging ownership. Other mutation/cache copies remain
  candidates for profiling.
- **Transport is serialized.** Tunix AHCI has one active non-NCQ command per
  port, a 64-KiB request ceiling, fixed DMA backing and a BSP worker. Software
  queue capacity and `vm.read_inflight` do not create hardware concurrency.
  Linux reported depth 32, a 4096-KiB request ceiling and 8192-KiB readahead;
  traces contained requests up to 4096 KiB. The control run confirmed depth 1,
  both limits at 64 KiB and no NCQ commands. Its slowdown is real, but still
  leaves a large gap. This control changes three settings together and cannot
  isolate the benefit of NCQ alone.
- **Persistence and metadata publication are much more frequent in Tunix.**
  Fresh ext2 writes use bounded 16-block edits with separate data and
  reachability publication rounds. Cache flushes also fence bounded batches,
  and dirty retirement can flush an owning source. Whole-workload traces saw
  329,305 ATA flushes before the patch and 329,274 afterward; write counts
  were likewise effectively unchanged (1,711,893 versus 1,711,861). Linux
  emitted 16 flushes. FreeBSD emitted one in the captured run. The latter is
  a comparison limitation: identical calls to fsync do not establish identical
  device-cache persistence policy. Offline e2fsck and byte checks do not settle
  that question. No durability rule was relaxed for the Tunix optimization.

NCQ data commands bypass QEMU's `ide_bus_exec_cmd` event. Peer traces therefore
also enable `execute_ncq_command_read`, `execute_ncq_command_write` and
`ncq_finish`; an absence of legacy data commands is not an absence of I/O.

## Upstream techniques and next work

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

Priorities supported by this investigation:

1. Implemented in V15.4/V15.5: merged canonical write plans, retaining layout/
   version and DMA ownership through completion, with explicit persistence fences.
   Fragmented layouts, sub-page blocks, tails and failures retain their contracts.
2. Completed in V15.3: no-read full-block replacement and canonical promotion,
   preserving partial writes, failed copies, mmap/COW coherence and preparation
   rollback. Physical-cache fallback remains under resource pressure.
3. Qualify larger requests and real transport concurrency, through AHCI NCQ or
   NVMe, with bounded per-request DMA ownership and completion retirement.
4. V15.2 replaces ordinary ext2 per-edit persistence with buffered metadata
   publication and whole-mount explicit synchronization; selective sync and
   writeback/fence separation remain later V15 work. The project accepts ordinary unjournaled
   crash limitations; these fences are not permanent requirements. Separate
   in-memory correctness from persistence and update writeback/error contracts
   together, rather than deleting flush calls from the existing algorithm.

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
refused-range demand fallback. The Doxygen documentation build also passed.
