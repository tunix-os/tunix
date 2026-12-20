# VFS ownership and cache foundations

The VFS owns paths, manages namespaces, publishes mounts and shares a cache
with reserved block I/O resources. Boot starts from the embedded root.
On disk boots, init checks the selected volume before activating it.
New images default to [ext4](ext4.md). [Ext2](ext2.md) roots and
[FAT32](fat32.md) data mounts are also supported.

See [writable filesystems](writable-filesystems.md) for mutation, admission
and synchronization. [File notifications](fsnotify.md) describe how the VFS
publishes committed changes and retires weak watches.

## Owning paths

`vfs::Path` owns a dentry. A dynamic dentry owns its parent and inode, an inode
owns its mount, and a mount owns its covered path. A root's self-parent is not a
reference. The mount publisher must pin the mounted root while it is visible;
`Mount::root` and `Dentry::mounted` are borrowed topology edges. This layout does
not yet support bind mounts. Bootstrap objects retain their initial owners for
the boot lifetime.

Backend destroy callbacks free the object itself; the common release code drops
its saved dependencies afterward. Detached ancestry is reclaimed iteratively,
so a deep final cwd release cannot exhaust the kernel stack. Atomic reference
counts require an existing owner or a publication lock when acquiring a pin.
They do not validate arbitrary pointers or protect names against rename.

Lookup returns owning paths; enumeration returns a copied `tunix_dirent`, never
a borrowed name. Backends must acquire lookup pins while holding their directory
publication lock, with an empty output path. Open-file descriptions own their paths; operation pins therefore survive
both directory removal and descriptor close. Final `File` destruction releases
that ownership after the backend release callback. Descriptor-table locks still
cover only slot/pin transactions, never backend calls or final reclamation.

A process holds cwd under a separate short spinlock. Reads and fork copy an
owning snapshot under that lock; chdir/fchdir swap the new owner under the lock
and release the displaced path afterward. Exit drops cwd after tasks retire,
while failed creation and final destruction also clean it up. `CLONE_FILES`
continues to share descriptor tables without sharing cwd between processes.

The resolver rejects unknown node types and confines ext2 and ext4 symlink
traversal. The in-memory managed inode factory accepts regular files and
directories. `vfs::image` uses permanent embedded backing or a lease on
an immutable disk image. See [disk execution](disk-exec.md) for lifetime
and authorization.

## Namespace synchronization and publication

`vfs_namespace.hpp` supplies link, unlink/rmdir, rename, revision validation and
kernel mount publication. A writer-preferring topology rwlock protects complete
resolver/getcwd walks. Lookups, enumeration and ordinary link/unlink hold its
read side and a sleeping per-directory mutex; disjoint directories can mutate
concurrently. Rename and mount attach/detach take the writer side. No recursion
or lock upgrade is allowed. Local lookup and enumeration callbacks inherit
the walker's lease. Inode metadata has a separate sleeping mutex.
Descriptor-table locks never span these operations. Data I/O runs outside
the topology lease.

[Userspace filesystems](userfs.md) look up cached names and attributes
under the lease. A miss pins the parent, releases the lease for the
provider request, then repeats the walk from its original base. Edits
reserve their directories and publish the result once. A retry of the
walk cannot resend a mutation.

The in-memory directory manager represents complete directories, with at most 4096 children each,
64 hash buckets and an ordered cookie list. Each change advances a directory
revision. A prepared link may require the observed revision and fail with EAGAIN
if stale. This manager retains no negative lookups. Disk backends implement
their own bounded edits and coherent inode identity.
Callers intern inode numbers and retain operation/data backing for the inode's
lifetime. Namespace owners explicitly retire children before dropping roots;
membership and ancestry pins otherwise keep the tree alive.

Rename atomically replaces the destination and changes ancestry. Directory hard
links, ancestry cycles, cross-mount moves, nonempty directory replacement and
mutation of active mountpoints are rejected. Open files retain removed inodes;
stat exposes zero links after the final unlink. Directory enumeration snapshots
the complete record while locked, drops topology/directory locks before user
copyout and advances the cookie only after successful copying. Cookies may have
holes; renamed entries receive new cookies. Concurrent mutation can therefore
change what a continuing enumeration sees, without exposing borrowed storage.

`MountBinding` owns the root before publishing the cover edge. It accepts only
roots from backends that explicitly opt into kernel mount publication (currently
managed namespaces, FAT32, ext2, ext4 and [userspace filesystems](userfs.md)),
and gives each mount one publication lifetime.
It rejects mount covers in backends without stable dentry identity (`Filesystem::mountpoints`),
stacking, bind aliases and cycles, including ownership cycles through detached
covers.

Detach removes the visible edge while retaining existing path pins;
`..` clamps at the detached root and getcwd fails with ENOENT. The mount keeps
its former cover alive until final reclamation. Ordinary unmount checks
busy references. The filesystem owner coordinates child retirement and cache
teardown. A user provider can attach a restricted private view through its
own mount endpoint.

## Native pathname ABI

`TU_FS_ABI_VERSION=2` expands `tunix_dirent::d_name` to 256 bytes. `TU_NAME_MAX`
is 255 bytes excluding NUL, and `TU_PATH_MAX` is 4096 including NUL. Native libc
uses the same record and publishes `NAME_MAX=255` and `PATH_MAX=4096`. Rebuild
native applications; this changes a fixed record layout, not just a libc macro.
Old undersized getdents buffers fail with EINVAL. There is no compatibility
translation for old binaries.

Ordinary file syscalls and exec pathnames accept up to 4095 bytes. Components
are checked in the resolver itself. `getcwd` constructs the result backward in
bounded caller storage instead of imposing a separate depth-16 pointer array.
The ELF interpreter field remains limited to 127 bytes.

## Shared cache

`kernel/include/kernel/file_cache.hpp` defines a backend object and a move-only
page lease. A backend object is an immutable identity with an owned I/O context;
it must not rely on a borrowed inode pointer. Cache entries pin this object until
eviction. Backend reads fill a complete 4096-byte page, including holes/tails.
File-data and filesystem-metadata objects use the same cache mechanism.
Embedded immutable files continue reading their permanent bytes directly.

### Cache admission and writeback reserves

| Resource | Admission and pressure behavior |
| --- | --- |
| Bootstrap storage | Start with 128 stable page descriptors. Eight prepaid metadata buffers keep space available for filesystem metadata. Ordinary data cannot consume that reserve. |
| Running cache | Grow descriptors in stable chunks and allocate payload frames on first fill. Spare RAM above the free-page reserve can fund residency. The global and per-mount caps are optional. See the [VM cache](vm-cache.md) for growth, reclaim and counters. |
| Cache contention | Index locks protect identity and pins. Per-page sleeping mutexes serialize contents. I/O and backend destruction run outside the index locks. Reclaim can release clean, unpinned pages. Dirty, pinned or failed backing needs explicit retirement. |
| AHCI writeback | Two request slots and two boot-allocated 64-KiB staging buffers per port are reserved separately from ordinary traffic. Reserved cache reads/writes/flushes use at most one page per transfer. Initialize the block metadata identity before pressure. |
| Reserve exhaustion | Return `EAGAIN`. Reserved submission needs no new staging allocation. A reserve provides capacity without guaranteeing latency. Preserve ordering between writes and flush. |

### Page leases and stable reads

A lease owns one page lock. Drop it before acquiring another page, calling flush
or reclaim, or releasing related namespace locks. `writable()` checks write
support and marks the page dirty before exposing a mutable pointer. Each such
admission advances a version. Writeback serializes on the backing object and
retains pins until device completion/retirement. Qualified backends can then clean
unchanged versions without a persistence fence; newer writes remain dirty. Explicit
sync additionally fences, even after completed pages are reclaimed. Neither a page
write nor QEMU termination alone substitutes for that device flush.

| Backend outcome | Caller contract |
| --- | --- |
| Failed read | No lease was published. The caller can retry. |
| `EAGAIN` on publication | Nothing was published. An explicit retry is allowed. |
| Other write or fence error | Retain failed backing, make the error sticky and reject further access/writeback. `fsync` propagates the error. Uncertain writes cannot be replayed automatically. |

Device reset and automatic recovery remain unsupported by this cache interface.

`cache::freeze` adds a stable read epoch to a backing identity. It returns EBUSY
instead of waiting behind a writeback owner. Under the writeback mutex it acquires
the optional backend media barrier, rejects pinned/dirty/failed
state, and invalidates all clean pages before admitting the first owner.

Further
owners share the epoch; `thaw` releases the barrier only for the last owner.
Writable leases and flush are refused while frozen. Backend callbacks run outside
the index lock, and failed admission preserves pages and rolls back the barrier.
An owner must retain its object reference through thaw. Backends without barrier
callbacks must provide their own external-content stability.

The block adapter returns one shared, boot-owned metadata identity per registered
device. It copies whole 4-KiB pages through the kernel block API and propagates
ATA cache flush. Its freeze callbacks acquire/release physical-media read leases;
Whole-disk `ReadOnlyView` and its slices hold frozen owners; selected partition
views share the medium session. Device sector counts must be page-aligned. Writable volumes acquire disjoint leases within a shared medium epoch and share
the physical cache identity; see [writable filesystems](writable-filesystems.md).
This adapter grants no userspace raw disk authority.

## Validation

`make test-vfs-path` runs the production reference implementation with ASan/UBSan:
concurrent pins, copy/move/self-assignment, last-owner reclamation and 20,000
levels of detached ancestry. It is part of `make test`.

SELF_TESTS builds run real kernel fixtures for open/unlink and descriptor-close
lifetime, hard links, replacement rename, revision invalidation, mount cycles,
concurrent lookup/mutation and getcwd/rename, copied enumeration during mutation,
failed-copy cookie preservation and exact namespace reclamation. They also cover
cache hits, pin-protected reclaim, retryable reads, concurrent dirty
versions, full dirty-data pressure, metadata-reserve progress and failed-flush
retention. The last fixture intentionally retains one dirty page for the rest
of the test boot; production builds contain no such injection.

Userspace tests exercise existing descriptor/fork/exec/confinement behavior,
255/256-byte components, 4095/4096-byte paths, long exec paths and concurrent cwd
changes. BIOS/UEFI and Bash tests cover the updated directory ABI. Normal AHCI
test profiles additionally verify shared metadata identity and real cache
read/write/flush with all 32 ordinary slots occupied and ordinary staging
allocation denied. Both IOMMU vendors and BIOS/UEFI use disposable disks. Preserve required MWAITX, AUTO and masked
service checks when changing process/descriptor ownership.

The generic `cache::read` helper serves both read-only and exclusive writable
partition views; slices still translate to the same physical backing identity.
V2 does not introduce duplicate per-inode disk data or file-backed user mmap.
`configure` changes the admission budget without allocating pages and refuses
shrinks across retained entries/frames. The background worker additionally
reclaims up to 64 clean entries per turn below 1024 free physical pages; it never
recurses into cache reclaim from the physical allocator. Writeback uses bounded
128-descriptor batches so the larger budget does not enlarge kernel stacks.
See [VM/cache contracts](vm-cache.md) and [measurements](storage-benchmark.md).

V3/V4 add adjacent-page requests, bounded speculative reads, dirty admission and
filesystem publication gates; see [range I/O and writeback](vm-cache.md). The
physical-media cache remains canonical. Ext2/FAT32 now stage larger writes and
permit deferred pure overwrites; structural and security edits retain explicit
ordering fences. See [filesystem durability](writable-filesystems.md).
