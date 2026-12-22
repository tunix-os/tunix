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
