# ext4 validation

Use [ext4](ext4.md) for supported formats and [filesystem sync](filesystem-sync.md)
for the application contract. These tests use disposable files and virtual disks.
They never require writing to a host block device.

## Reading the results

A successful write proves that Tunix accepted the bytes. A successful sync
also requires durability. To check both, the fixtures compare file contents
against an independent model, simulate losing volatile writes and ask another
implementation to recover the filesystem.

| Check | What can fail even if a clean Tunix remount works |
| --- | --- |
| Linux kernel replay | A descriptor, checksum or fast-commit record has an incompatible wire format. |
| e2fsprogs replay and read-only check | The journal replays but leaves an inconsistent bitmap, extent tree, inode count or directory. |
| Linux to Tunix | Recovery mishandles a transaction spanning the end of a log, a fragmented file, an external attribute or an open orphan. |
| Private boot preview | Init reads stale mount policy, or a refused root still changes the disk. |
| Native stress | A mapping, rename or concurrent operation observes stale bytes or loses a link. |
| Pressure | An allocation, checkpoint or cache eviction needs resources held by the operation it must retire. |

## Reproduce

Run `make -j32 TARGET` for each row on the Ryzen development host. Run
VM targets one at a time. Use recent host e2fsprogs with support for
`orphan_file`, `metadata_csum_seed` and `fast_commit`. These runs used 1.47.2. The Linux peer
requires a bootable Linux kernel and matching modules as described in the
[storage benchmark](storage-benchmark.md). Preserve the failing image and
serial log before repeating a test. The root and pressure targets keep
diagnostics and discard successful scratch media. Set `EXT4_KEEP_IMAGES=1`
to retain those images too. Allow several GiB per profile.

| Host target | Coverage |
| --- | --- |
| `test-ext4` | 1, 2 and 4 KiB blocks, checksums, lazy bitmaps, ACLs, user attributes, HTree, extent splits, malformed media and failed I/O. |
| `test-ext4-wide` | Sparse media with block numbers above 32 bits. Check both full and fast replay. |
| `test-ext4-ranges` | Preallocation, unwritten conversion, punching, zeroing, interleaved appenders, stale hints, space exhaustion and reuse. |
| `test-ext4-directory` | Indexed directories and link accounting. |
| `test-ext4-concurrency` | Group ownership, rebasing packed metadata and failures shared across writers. |
| `test-ext4-recovery` | Interrupt JBD2 and fast commits, reclaim orphans, then replay with host e2fsprogs. |

| Guest target | Coverage |
| --- | --- |
| `test-ext4-write`, `test-ext4-write-uefi` | AHCI writes, remounts and host verification. Vary `EXT4_BLOCK_BYTES=1024`, `2048` or `4096`, `EXT4_INDEXED=0` or `1`, `EXT4_DATA=ordered`, `writeback` or `journal`. |
| `test-ext4-root`, `test-ext4-root-uefi` | Boot after a crash, recovered fstab, pass zero and mandatory checks. |
| `test-ext4-linux` | Both directions of Linux kernel interoperability. |
| `test-ext4-tools` | Native formatting, tuning, file and namespace stress, remount and offline verification on 512 and 4096 byte sectors. |
| `test-ext4-pressure` | A 256 MiB guest streams 320 MiB in each data mode, runs eight concurrent writers and mixes mapped writes with 73,728 file creations. A 2 GiB guest verifies 3 GiB twice. Both must evict pages. |
| `test-tpkg-tools`, `test-tpkg-tools-uefi` | SQLite rollback and WAL, abrupt guest stop, independent WAL recovery and database checkpoint on reboot. |
| `test-nvme-read-uefi` | Read-only probing of FAT32, ext2 and ext4 on independent namespaces. |
| `test-nvme-persist-uefi`, `test-nvme-installed-uefi` | [Guarded NVMe access](nvme.md#explicit-native-persistence-qualification), refusal, executable readback and interrupted root recovery. Supply synthetic GPT and filesystem identities. |
| `test-grub-install` | Native installer, packaged root and UEFI boot. Repeat with `ROOT_FS=ext2` to check the alternate format. |

## Recovery evidence

The December 2026 host run exercised **1,134 power-loss cuts** across all
three block sizes. The test recorded successful fences and synchronization
points. At a cut it retained all previously fenced writes and selected
subsets of more recent writes. The 1,104 journal cases covered full and
fast commits, data modes, reuse and checkpoint transitions. The other
30 interrupted truncation and orphan cleanup.

The Linux guest recovered and read back 21 Tunix snapshots. In the opposite
direction Tunix's embedded checker recovered a Linux fast-commit workload
with fragmented extents, an external attribute and an open orphan.
Both BIOS and UEFI package tests recovered a SQLite WAL after abrupt VM
termination. The native utility tests also compared randomized range edits
with a host model and stressed concurrent cross-directory renames over open
targets. A journaled policy replacement put the root selector after
2,048 other entries. Init recovered this table in a private preview and
refused an otherwise identical table naming the wrong partition without
writing to either disk.

The fixtures sample possible write orders. They cannot certify every drive's
power-loss behavior, atomic sector size or firmware flush implementation.
The large-address test uses sparse backing, so it measures address handling
rather than full-volume throughput.

### Interoperability details

- The writer keeps the first block of a fast-commit group unpublished until
  its continuation and stop marker are stable. A full transaction that
  replaces fast records becomes durable before their recovery point moves.
- Upstream e2fsprogs 1.47 can skip a wrapped transaction when a fast area
  changes the journal boundary. Tunix avoids that layout when writing.
  The native checker also handles images created by other writers.
- External attribute blocks and extent-tree growth can require sector
  accounting and allocation decisions during replay. The writer falls back
  to physical logging when the delta would depend on unsafe replay behavior.
  See `ports/e2fsprogs/patches/0002-fast-commit-replay.patch` for the checker.

## Application workload

The native compiler fixture configures CMake and compiles 24 objects twice
per job count. The table gives both elapsed times in seconds from one
24-vCPU run of each format. Background scheduling and compiler work are
included. Small differences between the formats are within the variation
of this short sample.

| Jobs | ext4 first / repeat | ext2 first / repeat |
| ---: | ---: | ---: |
| 1 | 28.408 / 28.793 | 30.073 / 30.567 |
| 4 | 8.385 / 8.740 | 8.633 / 8.458 |
| 12 | 5.859 / 5.274 | 5.641 / 5.361 |
| 24 | 4.661 / 4.643 | 4.477 / 4.620 |

Use `make -j32 benchmark-compile` with the saved native compiler products.
This comparison does not include boot or toolchain construction.

## Storage measurements

The December 2026 development runs used the same `fsbench` workload in
separate Q35 KVM guests on a Ryzen 9950X. Guest RAM was 8 GiB, preallocated.
The two vCPUs used host threads 1 and 2. The eight-vCPU runs used 1–4
and 9–12. Helpers stayed on 0, 8, 16 and 24. Tunix used LTO and MWAITX.
The Linux peer used 7.3.8-jbox3-xanmod2 and a static build of the benchmark.

Both guests used 4 KiB filesystem blocks, 512-byte logical sectors and
raw images on host tmpfs with QEMU writeback caching. The NVMe device
offered four I/O queues. Tunix used its booted root, Linux a separate data
volume. These tests measure software and virtual-device costs. They cannot
predict a physical drive's flush latency.

### Bulk I/O

Times in milliseconds are medians of three runs, except the single 12 GiB
pressure run. Each run writes a scratch file, verifies and removes it, then
writes another file of the same size. Write includes pattern generation
and the second file's final `fsync`. Read includes byte verification on its
second pass. Unlink covers the first file's removal. No cache flush is
forced between read passes.

| File and device | Guest and format | Write + sync | Read + verify | Unlink |
| --- | --- | ---: | ---: | ---: |
| 512 MiB NVMe | Tunix ext4 ordered | 137 | 66 | 10 |
| | Tunix ext4 writeback | 137 | 67 | 10 |
| | Tunix ext4 journal | 351 | 67 | 10 |
| | Tunix ext2 | 154 | 66 | 23 |
| | Linux ext4 ordered | 85 | 37 | 6 |
| | Linux ext4 writeback | 85 | 36 | 6 |
| | Linux ext4 journal | 262 | 41 | 17 |
| 512 MiB AHCI | Tunix ext4 ordered | 233 | 67 | 10 |
| | Linux ext4 ordered | 81 | 37 | 6 |
| 4 GiB NVMe | Tunix ext4 ordered | 1,099 | 535 | 88 |
| | Tunix ext2 | 1,239 | 536 | 190 |
| | Linux ext4 ordered | 514 | 295 | 49 |
| 12 GiB NVMe | Tunix ext4 ordered | 4,170 | 3,561 | 173 |
| | Linux ext4 ordered | 1,489 | 1,465 | 43 |

The 12 GiB file exceeds guest RAM. This test exposed a cache accounting
error when metadata occupied frames needed for the next transfer. The
corrected path counts all backing and can retire cold pages before trying
to allocate more. The guest must show actual eviction and the host checks
every surviving byte independently after recovery.

### Synchronized appends

Each of 2,048 appends writes 4 KiB and calls `fdatasync`. Each column
reports the median of that percentile over three runs, in microseconds.
Both guests used ordered mode on NVMe with the same volume size.

| Filesystem size | Fast area | Guest | p50 | p95 | p99 |
| --- | ---: | --- | ---: | ---: | ---: |
| 512 MiB | 64 blocks | Tunix | 41 | 53 | 218 |
| | | Linux | 41 | 46 | 55 |
| 16 GiB | 512 blocks | Tunix | 41 | 52 | 58 |
| | | Linux | 36 | 43 | 46 |

A small fast area reaches its checkpoint boundary more often. Tunix
folds those records into a full transaction before reusing the space.
In a separate small-image comparison, fast commits cut median append
latency from 84 to 45 µs. Full commits gave a lower p99 of 124 µs in
that comparison. Reproduce with `STORAGE_BENCH_MIXED=1`,
`STORAGE_BENCH_LARGE=32` and `STORAGE_BENCH_VOLUME_MIB=512` or `16384`.

### Mixed operations

These are elapsed milliseconds on the same 16 GiB volumes, again
medians of three runs. Each data phase touches 8,192 pages. The
namespace phase uses 8,192 files in one indexed directory.

| Workload | Tunix ordered | Linux ordered |
| --- | ---: | ---: |
| Random 4 KiB writes and data sync | 20.95 | 5.31 |
| Random reads and verification | 12.98 | 3.40 |
| Shared mapped edits, sync and unmap | 11.08 | 4.22 |
| Create and sync the directory | 59.88 | 25.27 |
| Rename, stat and sync the directory | 74.51 | 31.73 |
| Unlink and sync the directory | 50.36 | 13.40 |

The largest remaining differences are small random operations, metadata
and concurrent publication. Tunix ext2 images omit directory indexing by
default. Their namespace timings would also reflect that format difference.
See the [benchmark controls](storage-benchmark.md) for reproduction and
phase-level profiling.

### Concurrent files

The eight-vCPU test releases workers together. Each writes its own file,
syncs it and verifies the contents twice. Times include the wait for the
last worker to exit. The bulk workload divides 512 MiB across the workers.
The second workload gives **each** worker 2 MiB and syncs every 4 KiB.
Increasing the worker count therefore increases the total work in that test.

| Workload | Workers | Tunix ms | Linux ms |
| --- | ---: | ---: | ---: |
| Bulk | 2 | 220 | 112 |
| | 4 | 164 | 86 |
| | 8 | 154 | 76 |
| | 16 | 167 | 71 |
| | 32 | 183 | 73 |
| Sync per edit | 8 | 101 | 52 |
| | 16 | 176 | 79 |
| | 32 | 426 | 135 |

These medians and the bulk and mixed results above precede the final
allocation-locality adjustment. Short interleaved appends could leave
hundreds of tiny extents per file. The allocator now seeks growth space
elsewhere before wrapping into another stream. In a separate three-pair
comparison this reduced 32-worker synchronized time from 396 to 352 ms
and the slowest worker's p99 from 1,480 to 1,285 µs. At 16 workers the
time increased from 184 to 196 ms while the worst p99 fell from 770 to
745 µs. Bulk times changed by less than 2%. With only three samples,
small differences should be treated cautiously.

Use `STORAGE_BENCH_STREAMS` for the worker count. For the second test set
`STORAGE_BENCH_SYNC4K=1` and `STORAGE_BENCH_LARGE` to twice that count.
