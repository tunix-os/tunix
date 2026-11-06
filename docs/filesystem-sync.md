# Buffered I/O and synchronization semantics

This is the approved V15.1 contract for kernel filesystems, following the
[desktop performance priorities](design.md#project-priorities). It defines the
V15 target; V15.2 implements buffered ext2 publication with coarse synchronization;
V15.3 adds no-read replacement and canonical promotion. V15.4/V15.5 implement completion-only writeback and per-device pressure policy;
V15.6/V15.7 complete selective synchronization and broader qualification. Current narrower
interfaces and FAT32 persistence policy are identified below and in
[writable filesystems](writable-filesystems.md). Ordinary ext2 allocation and namespace edits are buffered; FAT32 retains its
existing structural fences.

## Visibility and persistence

A successful ordinary write accepts the returned byte count into the live file
state. Subsequent reads observe those bytes through the coherent file cache;
file descriptors and shared mappings must agree. Short writes publish only the
accepted prefix. Allocation failure, failed user copies and concurrent truncation
must not expose stale bytes or leave inconsistent live allocation state.

Acceptance does not promise stable storage. File growth, allocation, truncate,
permission changes and namespace edits may leave dirty data and metadata in RAM.
The kernel can write them out in the background or under memory pressure. It
need not flush a device on each edit, allocation batch, eviction or ordinary close.
Allocation initially remains immediate in memory; delayed allocation is separate.

Publication, device-write completion and persistence are separate events. A
completed writeback can permit reclaim without a device-cache flush when no
in-flight device access remains. Explicit synchronization must still fence earlier
completed writes, even if their cache pages have since been reclaimed. Redirtying
must survive an older completion. A live DMA pointer cannot be freed merely
because the application no longer needs its contents.

These semantics follow Linux's distinction between successful
[write](https://man7.org/linux/man-pages/man2/write.2.html) and explicit
[synchronization](https://man7.org/linux/man-pages/man2/fsync.2.html).

## Operation contract

| Operation | V15 completion requirement |
| --- | --- |
| Ordinary write/pwrite/writev | Return the accepted count after coherent live publication. No implicit persistence boundary. Pressure may throttle the writer. |
| Growth, truncate, chmod/chown/ACL and namespace edits | Publish coherent live metadata and enforce permissions immediately. Disk persistence may be deferred. Runtime setuid/setgid stripping still precedes exposure of replacement data. |
| close, process exit, munmap | Release references; none is an implicit fsync. Necessary reclamation may perform I/O without making close a persistence promise. |
| fsync on a regular file | Complete prior dirty data and associated file metadata, including allocation and mapping dependencies needed to retrieve it, and the required device-cache flush. Return an error if synchronization fails. |
| fdatasync | Same data-integrity requirement, including changed size and allocation mappings; unrelated timestamp-only metadata need not be synchronized. Persisting additional packed metadata is permitted. |
| O_SYNC write | Synchronize the accepted write and associated file metadata before reporting success. Does not automatically synchronize its containing directory. |
| O_DSYNC write | Synchronize the accepted write and metadata needed to retrieve it. Both flags remain open-description properties; F_SETFL cannot silently remove them. |
| fsync on a directory | Persist that directory's prior namespace edits and required structural dependencies. Does not imply synchronization of all child file contents. |
| MS_SYNC on MAP_SHARED | Complete prior dirty mapped data in the requested range and necessary file metadata, with persistence as for data synchronization. Page rounding and dependency closure may write more. |
| MS_ASYNC | No persistence promise; dirty tracking/background writeback may satisfy it without immediate submission. MAP_PRIVATE modifications remain private. |
| Clean unmount or shutdown | Stop new mutations, complete dirty data/metadata and device flushes, then publish the clean state. Failed completion must not report a clean filesystem. |

Explicit synchronization covers modifications completed before the call, with
no promise of a consistent snapshot of racing writers. Callers must coordinate
writers for a stable snapshot. Later modifications can invalidate an earlier
synchronized state. Synchronization is not an atomic multi-file transaction.

Linux's [fsync documentation](https://man7.org/linux/man-pages/man2/fsync.2.html)
distinguishes required data metadata from other metadata and requires separate
directory synchronization for persistent names. Its
[msync documentation](https://man7.org/linux/man-pages/man2/msync.2.html)
distinguishes waiting for mapped writeback from asynchronous dirty tracking.

## Persistent names and application recipes

To persist a newly created file: finish writing, fsync the file, then fsync its
parent directory. Newly created ancestor directories also need synchronization
in their parents. To persist an ordinary replacement: write a temporary file,
fsync it, rename it, then fsync the destination directory; synchronize the source
directory too for a cross-directory rename. To persist unlink, synchronize its
parent directory. Hard links likewise require synchronization of the affected
namespace and inode metadata dependencies.

These recipes express synchronization boundaries, not journaled crash-atomic
replacement. In particular, an interrupted unjournaled rename can require fsck.
An already-open unlinked file remains usable until its final references retire;
no pathname persistence is promised for that description.

## Errors and crash expectations

Background I/O failure must be retained for subsequent synchronization rather
than disappear with a reclaimed page. V15.6 will provide per-open-description
observation of writeback-error sequences; reporting an error does not repair the
underlying failure or authorize recycling DMA backing still in use. A failed sync
can have persisted a prefix and must not be reported as successful or retried as
though it had no effects. Read-only/poison policy remains explicit.

Unjournaled ext2 may lose unsynchronized changes or require fsck after a crash.
Do not require every interrupted edit to leave a clean or immediately mountable
filesystem. Ordinary crash ordering is not strengthened with a flush per edit.
Successful synchronization must still honor the operation contract, subject to
the device correctly reporting completion and honoring flushes. QEMU termination
on a live host is not equivalent to physical power loss: host caches may retain
writes. Tests must distinguish these cases.

## Current implementation audit and migration gates

| Current code or fixture | V15 follow-up |
| --- | --- |
| `kernel/fs/ext2_mutation.cpp`: default ext2 edits use one buffered publication gate | V15.2 complete; synchronous mode retains legacy rounds and runtime allocation/reuse exclusion. |
| `kernel/fs/ext2_vfs.cpp::sync_file`, FAT32 equivalent, and `file_pages::Source::sync` | Buffered ext2 uses a whole-mount data/metadata dependency closure in V15.2. FAT32 and synchronous ext2 retain the narrow inode/entry path. V15.6 completes selective synchronization. |
| `kernel/sys/files.cpp` and `vfs::Operations::sync(File&)` | Both syscalls currently share one callback. Carry full/data-only intent into filesystem synchronization in V15.6; conservative full synchronization remains valid during migration. |
| `cache::complete`, dirty versions and physical/inode alias ownership | Retain coherent ownership while separating completion/reclaim from device fencing in V15.4--V15.6. |
| `userspace/tests/filesystem.cpp` persistence and namespace cases | Existing live tests cover flags, mapped writes, fsync and fdatasync. Ext2 fixtures now explicitly synchronize their parent directories; fsbench also synchronizes truncate and final namespace changes outside operation timing. |
| `tools/ahci_test.py` and storage peer fixtures | Keep exact-byte/fsck checks for cleanly synchronized workloads; classify deliberately interrupted unsynchronized workloads separately. Do not silently waive corruption in synchronized cases. |
| `fsbench` and command traces | Retain write+fsync timing, and report buffered write time separately. Flush counts should follow explicit sync/clean-state boundaries, not scale with every 64-KiB edit. |

V15.1 completed the semantic contract and audit without runtime changes. V15.2
implements buffered ext2 with a coarse dependency closure; its validation is
recorded in `docs/vm-cache-plan.md`. Remaining stages must retain and extend
coverage of:

- Full and partial writes, ENOSPC, failed copies, sparse tails, mmap/truncate races
  and immediate permission/privilege changes.
- File growth plus fdatasync, full fsync, both synchronous flags, and persistent
  create/rename/unlink with explicit directory synchronization.
- Dirty-again-during-writeback, reclaimed-but-not-yet-fenced writes, device flush
  failures and delayed error observation through multiple open descriptions.
- Graceful reboot/unmount versus interrupted unsynchronized execution, including
  independent byte checks and fsck with appropriately different expectations.
- AHCI and NVMe request sizes, flush counts, CPU costs and repeated pinned Linux
  ext2 and ext4-on-ext2 comparisons, with equivalent explicit sync boundaries.
