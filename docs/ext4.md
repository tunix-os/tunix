# ext4

New ext4 roots use `rw,noatime,data=writeback` in fstab and
`journal_data_writeback` in the superblock. Reads leave access times unchanged.
The journal protects metadata, but after a crash a file may contain stale data.
Use `ROOT_OPTIONS=rw,noatime,data=ordered` for data-before-metadata ordering.

Use
`fsync` for data that must survive a crash. After creating or renaming a file,
sync the containing directory too.

New images and the packaged `mkfs.ext4` enable `metadata_csum` and
`metadata_csum_seed`. Tunix verifies CRC32C when reading protected metadata
and updates the checksum when writing it. Volumes with `metadata_csum` alone
use the filesystem UUID to derive the seed. These checks cover metadata,
including inodes, extent blocks, directories and allocation bitmaps. They
do not detect corruption of ordinary file contents.

## Choosing a format

| Task | Command |
| --- | --- |
| Fresh desktop | `make -j32 demo` |
| Journal file contents as well as metadata | `make -j32 demo ROOT_OPTIONS=rw,data=journal` |
| Disable fast commits on a new image | `make -j32 demo ROOT_OPTIONS=rw,nofast_commit` |
| Create an ext2 demo | `make -j32 demo ROOT_FS=ext2` |
| Boot an existing disk | `make -j32 run ROOT_DISK=1 ROOT_IMAGE=/path/to/root.img` |

**Demo recreates the specified image.** Keep persistent volumes separate.
Changing the build default does not convert an existing [ext2](ext2.md)
volume. An installed system uses its [fstab](mount-filesystems.md).

On a running guest, use `lsblk` to identify the filesystem. This example
mounts a second, already formatted partition at an existing mount point.

```sh
mount -t ext4 -o rw,data=ordered,commit=5 tunix:disk1p1 /mnt
mount
df /mnt
umount /mnt
```

Tunix also accepts `UUID=`, `PARTUUID=` and `tunix:<filesystem-uuid>`.
[Storage authority](storage-capabilities.md) applies to the selected partition.
Use the disk tools on an **unmounted** partition.

| Tool | Purpose |
| --- | --- |
| `mkfs.ext4` or `mkfs -t ext4` | Create a filesystem. **Destroys existing data.** The packaged configuration enables fast commits. Use `-O ^fast_commit` to omit them. |
| `dumpe2fs -h`, `tune2fs -l` | Inspect features, state, UUID and defaults. |
| `tune2fs -o journal_data_writeback` | Set the on-disk data policy. Explicit mount options take precedence. |
| `fsck.ext4 -p`, `e2fsck -p` | Replay the journal and perform automatic safe repairs. Investigate uncorrected errors offline. |
| `e2fsck -fn` | Audit a clean, unmounted volume without writing. This cannot apply pending journal records. |
| `resize2fs` | Change filesystem size offline within the available partition. This does not resize the partition itself. |
| `debugfs`, `e2image`, `e2undo` | Inspect and maintain offline images. Check the target identity and retain a backup before writing. |
| `lsattr`, `chattr`, `filefrag` | Inspect or change supported inode flags and inspect file extents on a mounted volume. |

## Journal policy

`mount` reports the resolved policy. Options can be set in `/etc/fstab`
or on the mount command line. The image builder writes `ROOT_OPTIONS` to
the new root's fstab. Without an explicit option, Tunix reads the ext4
superblock defaults, including the supported journal settings in
`s_mount_opts`. The disk cannot grant extra mount permissions this way.

| Option | What reaches durable storage |
| --- | --- |
| `data=ordered` | Write dependent file data before committing its metadata. |
| `data=writeback` | Default on new Tunix roots. A background metadata commit may precede the data. After a crash file contents can be stale. Explicit synchronization still drains data. |
| `data=journal` | Include modified file blocks in JBD2 transactions. Home writes can follow a durable commit. This requires more log traffic. |
| `fast_commit` | Require the on-disk fast-commit feature and an eligible data mode. Individual edits can still require a full commit. |
| `nofast_commit` | Use full transactions only. Automatic with `data=journal`. An explicit conflicting request fails. |
| `commit=N` | Periodic commit interval in seconds. Zero selects the default of five seconds. Credit pressure or explicit sync can commit earlier. |

A privileged `chattr +j` selects data journaling for an individual file on
a journaled filesystem. Directory inheritance and mapped writes use the same
data policy. Volumes formatted without a journal have no replay protection
and reject journal-specific mount options.

### What a commit does

The journal belongs to one mount. Changes reserve credits and prepare block
images before publication. Repeated edits to one metadata block share a
pending image. Credits come from the journal geometry and a memory budget.
The worker commits outstanding work even when no application calls `fsync`.

| Stage | Invariant |
| --- | --- |
| Prepare | The allocator validates live bitmaps and excludes filesystem structures. A failed preparation can release reservations without publishing the edit. |
| Commit | Write descriptors and checksummed images, order the required data, then seal the transaction. A device with FUA can make the final marker durable after the preflush. Other paths use a final flush. |
| Checkpoint | Copy committed images to their home addresses. Deferred checkpoints can combine newer versions. A block that might still be replayed cannot be reused unsafely. |
| Retire | Release log space only when the home writes are durable. Unmount drains outstanding work before publishing a clean filesystem. |
| I/O error | Preserve the first failure. Do not acknowledge a failed commit, replay uncertain writes, or publish a clean unmount. |

Fast commits record the inode and eligible allocation ranges in the ext4
fast-log area. Consecutive syncs can share a transaction sequence. Each
completed delta ends with a checksummed tail. A transaction that needs a
directory change, a data image, an unsafe range replay or more fast-log
space uses physical JBD2 records. In particular, an external attribute block
can affect sector accounting and replaying a growing extent tree can
allocate a block needed by a later range. The writer avoids these ambiguous
cases even when the local checker knows how to repair them.

Read the cumulative counters with `sysctl`. Compare two samples around a
workload, since other mounts contribute too.

| Counter under `fs.ext4.` | Counts |
| --- | --- |
| `fast_commits`, `full_commits` | Completed delta and full transactions |
| `log_bytes` | Traffic written to the journal |
| `checkpoints` | Committed work copied back to home locations |
| `aborts` | Journal failures. Inspect `dmesg` and check the volume offline. |

## Recovery and boot

The kernel reads clean on-disk structures. A dirty journal or outstanding
orphan recovery returns `ENOTRECOVERABLE` to the mount path. The trusted
e2fsprogs checker handles replay **before** a writable mount. A direct
mount syscall cannot run a userspace checker on the caller's behalf.

1. Early init runs from embedded recovery. When a journal may contain a new
   fstab, the checker first recovers a private copy-on-write view. Only
   modified pages need private frames. Complete replacements skip the read
   of the old home block. Closing the preview releases its frames without
   writing to the partition.
2. Init uses the recovered policy to decide which operations may change
   the actual disk. Pass 1 requests a root check. Pass 0 skips the normal
   check but a writable journaled filesystem still needs journal replay.
3. After repair, init reads the policy again before activating the final
   root. Additional checked volumes follow in pass order. Failed mandatory
   checks prevent activation.

A manual writable `mount` can also run journal-only recovery. For a
read-only mount that needs repair, unmount and check the partition explicitly.
See [boot and mount policy](mount-filesystems.md) for authority and error handling.

## Disk and file interfaces

| Area | Support |
| --- | --- |
| Geometry | 1, 2 and 4 KiB blocks, at least the logical sector size. The `64bit` layout has 64-byte descriptors and 48-bit physical extent addresses. |
| Allocation | Extent trees, unwritten ranges, holes, flex groups, lazy bitmaps, `meta_bg`, sparse backup superblocks and reserved resize structures. |
| Integrity | Metadata CRC32C, legacy group checksums, internal JBD2 and orphan tracking. |
| Names and attributes | Linear and HTree directories, hard links, symlinks, UID/GID, mode, POSIX ACLs, supported inode flags and `user.*` attributes. |
| Ranges | `posix_fallocate`, `fallocate` with keep-size, hole punching and zeroing, `SEEK_DATA`, `SEEK_HOLE` and FIEMAP. |
| Synchronization | Buffered I/O, shared writable mappings, `msync`, `fsync`, `fdatasync`, `syncfs`, mount freeze and shutdown. |

Select `-t ext4` for an extent volume. The kernel checks feature masks before
mounting. Unsupported formats include external journals, bigalloc, inline
data, encryption, case folding, verity, quota files and external attribute
value inodes. Enabling an arbitrary option with a newer host tool can
therefore make an image unmountable. The image builder sets its feature
list explicitly in `tools/root_image.py`.

### Inode flags and attributes

`lsattr` displays the inode flags. Use `chattr` on a regular file or
directory. The setter requires a writable mount, descriptor rights
`IOCTL` and `METADATA`, and the owner or root. Protected flags and the
journal policy require root. An active executable lease blocks changes.

| Flag | Meaning in Tunix |
| --- | --- |
| `i`, `a` | Immutable or append-only. A change of protection fails with `EBUSY` while writers remain open. |
| `S` | Synchronous file or directory updates. |
| `D` | Synchronous namespace operations in a directory. |
| `j` | Journal file data. The transition drains the previous mode before changing the flag. |
| `T` | Treat a directory as a top-level tree when placing child directories. |
| `A`, `d` | Preserve no-atime and no-dump hints. |
| `e`, `I` | Extent and indexed-directory layout. Only the filesystem can change these. |

The shared [permission and ACL rules](writable-filesystems.md#ext2-namespace-permissions-and-acls)
also apply to ext4. Generic attribute syscalls expose `user.*` on regular
files and directories. They cannot write security labels or replace ACLs.
Inodes with extended time fields preserve nanoseconds and the extra epoch
bits. Shorter records retain second precision.

### Inspecting sparse files

- `SEEK_DATA` and `SEEK_HOLE` take absolute offsets. End of file is an
  implicit hole, but starting at or beyond it returns `ENXIO`.
- `FALLOC_FL_KEEP_SIZE` can reserve blocks beyond EOF. Punching a hole
  requires this flag. `FALLOC_FL_ZERO_RANGE` retains allocated space.
  Unwritten blocks read as zeros.
- `filefrag -v` uses FIEMAP. Extent offsets are relative to the filesystem.
  Reports can become stale as the file changes and grant no raw disk access.
  The descriptor needs `READ`, `STAT` and `IOCTL`. Asking for a synchronized
  report also requires `SYNC`.

## Allocation locality

Directory placement uses free-block, inode and directory counts from flex
groups. File allocation tries the previous extent's end first. If another
writer has taken that space, the allocator looks for room to grow before
wrapping into other streams. Continuations leave newer windows in place.
Each candidate still requires a group lease and a live bitmap check.

These windows reserve no blocks. When the preferred run cannot be found,
the allocator retries without the hints before reporting a full disk.
`fs.ext4.reservation_kib` adjusts the window. Use `filefrag` to inspect a
file's actual extents and `posix_fallocate` to request real backing.

## Implementation map

`ext4_crc.cpp` computes CRC32C for ext4 and JBD2 with general registers.
For block-sized inputs it runs three independent streams and joins them
in byte order. Only the first stream takes the caller's seed. Small records
and partial tails use the same uncomplemented CRC directly.

JBD2 can also checksum three separate dirty blocks together. Each starts
with the journal payload seed and produces its own descriptor tag. The log
escapes any leading journal magic before checksumming and completes all
tags before sealing the descriptor. Submission and replay keep block order.

Run `make test-ext4-crc` to check unaligned reads, seeded continuation,
independent tags and page boundaries against a byte-oriented reference.

| Component | Responsibility |
| --- | --- |
| `kernel/fs/ext2*.cpp` | Shared volume, VFS, permissions, directory operations and staged mutations. The selected format controls admission and publication. |
| `kernel/fs/ext4*.cpp` | Geometry, checksums, placement, extent edits, journal and fast-commit encoding. |
| `kernel/fs/file_pages.cpp`, `cache.cpp` | Canonical [VM ownership](vm-cache.md), batched page transitions, demand reads and writeback. |
| `userspace/tools/mount.cpp`, `ports/e2fsprogs/` | Recovery policy, checker and administration tools. |

The on-disk references are Linux v6.12
[ext4](https://github.com/torvalds/linux/tree/v6.12/fs/ext4),
[JBD2](https://github.com/torvalds/linux/tree/v6.12/fs/jbd2) and the
[format documentation](https://www.kernel.org/doc/html/v6.12/filesystems/ext4/index.html).
Tunix uses its own VM and block layer. See [validation](ext4-validation.md)
for replay tests, failure boundaries and measured costs.
