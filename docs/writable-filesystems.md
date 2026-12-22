# Writable filesystems and disk root

The kernel mounts [ext4](ext4.md), [ext2](ext2.md) and [FAT32](fat32.md).
`make run` starts from the embedded root. Add `ROOT_DISK=1` for a persistent
disk. `make demo` creates a fresh ext4 image each time.

Ext2 and ext4 share permission checks, directory operations, inode leases
and canonical data pages. This page describes the common contracts and
the unjournaled write paths. For ext4 transactions, data modes and replay,
see [journal policy](ext4.md#journal-policy).

## Ownership and concurrency

Selected writable volumes share a generation-tagged physical-medium session.
Nonoverlapping partitions coexist; overlapping claims and raw whole-medium IO
remain excluded. Compatible repeated mounts reuse one filesystem/inode cache.
Discovery/selection occur within the shared epoch, with one physical sector-mask
router across the inode domains. Stale epochs cannot read, flush or release a
new owner. Uncertain media failures retain the failed claim. See
[mount administration](mount-filesystems.md) for user authority and lifetime.

Namespace changes take the VFS topology writer. Each disk mount also has a
sleepable lifecycle lock plus a file-ownership domain. Ext2 and ext4 regular-file operations
use per-inode admission and ordered allocation-group leases. Independent sessions
own their staging and can publish concurrently under shared domain/cache leases;
retirement and durability take exclusive admission.

Inode metadata has a short
separate lock for permission/stat snapshots. No descriptor-table or file-position mutex spans backend I/O or waits.
Regular files use the [canonical file cache and mapping contracts](vm-cache.md);
metadata and unowned disk slices retain physical cache identities.
Directory/ACL/truncate operations retain exclusive lifecycle admission; FAT32
retains its serialized mutation engine. See [cache locking](vm-cache.md).

Ext2 uses reclaimable inode and dentry caches with runtime shrink targets. FAT32
currently caps those caches at 1024 inodes and 4096 stable dentries. Entries are
retired on unlink; open files, cwd references and images keep orphan inodes alive
until their final release. Rename changes pinned ancestry atomically at runtime.
FAT short/long aliases share an inode. Writable FAT inode numbers are mount-local,
monotonic identities, independent of reusable on-disk directory slots. Renaming
an open file preserves that identity; reusing its old slot does not retarget it.
Read-only mounts retain their earlier bounded immutable-view contracts.

## ext2 namespace, permissions and ACLs

The existing checked ext2 profile now supports sparse writes, direct through
triple-indirect block allocation, truncate, create, mkdir, unlink/rmdir, hard and
symbolic links, rename, chmod/chown and second-resolution timestamps. The VFS
checks search and parent write permission, sticky directories, supplementary
groups, umask and directory setgid inheritance. Open descriptions retain the
access admitted when opened. Writes, truncation and ownership changes clear
stored set-ID bits. Hard links to someone else's privileged or non-writable file
are restricted. Symlink chmod without following the link is unsupported.

Access/default ACLs use Linux-compatible ext2 xattrs and the POSIX.1e **draft**
ACL model. Named user/group entries and mask participate in access checks;
chmod changes the owner/mask/other projection. Default inheritance intersects
requested creation permissions and supersedes umask; directories inherit default
ACLs. The external xattr block is rebuilt with native hashes and reference-counted
copy-on-write; unrelated inline/external attributes are preserved. Invalid ACLs
fail closed. Bounds remain 64 ACL entries and the admitted ext2 xattr profile.

Libc provides the bounded `<sys/acl.h>` interface, numeric text conversion and
entry/permission iteration. Disk tools support `getfacl [-n|-a|-d] FILE...` and
`setfacl [-d] --set ACL FILE...`, `setfacl -b FILE...`, `setfacl -k FILE...`.
There is no name-service qualifier lookup, recursive traversal or `-m` editor yet.
This is not a claim of complete Linux libacl or finalized POSIX ACL compatibility.

## Executable authority

An owning immutable image snapshot captures authorization, size, owner, mode and
mount policy under an inode image lease. Writable opens and image leases exclude
one another with `ETXTBSY`; the last image lease retires on an ordinary reclaimer.
Renaming/unlinking a running image preserves the backing lifetime. Disk execution
never grants an authenticated service role.

Stored setuid/setgid transitions require an explicitly non-nosuid mount. They
change effective/saved IDs while preserving real IDs and supplementary groups.
SGID execution requires the group-execute bit. `PR_SET_NO_NEW_PRIVS` is irreversible,
inherited by fork and preserved through exec; it and `nosuid` suppress transitions.
Credential changes serialize with exec. Image, credentials and a prepared private
FD table commit together; failed exec leaves old credentials and CLOEXEC FDs intact.
Secure exec fills missing standard descriptors with `/dev/null`.

The initial stack supplies AT_UID/EUID/GID/EGID/SECURE. Libc records auxv before
constructors, provides getauxval/secure_getenv, and filters loader/locale/shell
control variables for secure execution. Secure interpreters and `O_TUNIX_IMAGE`
opens require absolute, symlink-free paths whose components are root-owned and
not group-class/other writable (including ACL mask authority). The
[runtime loader](runtime-loader.md) searches `/lib` and `/usr/lib` and permits
trusted library aliases in the final component of an image-source open.
Secure execution rejects RPATH/RUNPATH. Set-ID scripts cannot elevate privileges.

## FAT32 policy

FAT32 supports writes, growth/truncate, create/mkdir, unlink/rmdir and rename.
Growth allocates and zeroes clusters; FAT has no sparse-hole representation.
Mirrored tables are updated together; active-FAT mode leaves the inactive table
unchanged. FSInfo counts are recomputed at admission and maintained, including a
validated backup. New names preserve strict UTF-8 through UTF-16 LFN records and
receive deterministic collision-checked ASCII short aliases. Matching retains the
approved ASCII-insensitive/non-ASCII-exact policy; legacy aliases decode CP437.

Ownership and permissions come from a trusted mount policy (default uid/gid 0,
file/directory masks 0022). FAT read-only attributes remove write access. Modes,
ACLs, symlinks, hard links and chown are not persisted; unsupported mutations return
`ENOTSUP`. Interchange mounts are nosuid/nodev/noexec. Files are bounded by the
32-bit size field and existing chain limit; names retain the 255-byte VFS bound.
Modification timestamps are stored as UTC with FAT's two-second precision and
1980–2107 representable range. There is no local-time/DST conversion.

## Durability, errors and clean unmount

Ext2 buffers ordinary data and structural metadata by default. Explicit sync
uses bounded per-inode physical dependencies, with full-mount closure for unknown
or overflowing dependencies. FAT32 retains synchronous structural edits.
[The synchronization contract](filesystem-sync.md) defines visibility, persistence
boundaries and the current limits of these Linux-style desktop semantics.

Each bounded mutation stages changes privately before publication. ext2 stages
at most 64 filesystem blocks; FAT stages at most 64 4-KiB pages. Allocation and
reclamation split larger work into bounded edits. Ext2 writes stage up to sixteen
filesystem blocks per edit; FAT32 writes accept up to 64 KiB and use geometry-bounded
growth batches. Ext2 uses per-group allocation cursors and byte/bit-scan skipping;
FAT keeps checked chain cursors, invalidated by chain mutation.

Full ext2 block replacements skip old-data reads; adjacent fully staged sub-page
blocks can publish together. Ext2 reserves canonical inode pages before publication,
reclaiming cold residency when needed; regular data does not fall back to a second
physical-cache copy. Partial blocks, packed metadata and private COW contents remain preserved.
See [write preparation and ownership transfer](vm-cache.md#range-mapping-and-write-preparation).

Faultable user copies run outside the filesystem I/O guard. A separate mutation
reservation retains whole-call append/write ordering while input pages are copied;
read faults never acquire it. Ext2 reserves per inode and uses at most eight
heap-owned operation workspaces per mount, with private input buffers. FAT retains
its mount-wide reservation and prepaid buffer.
Readers stage a bounded chunk under the I/O guard and release it before copyout.
The open-description position reservation still spans the full operation, and
completed prefixes retain ordinary short-I/O semantics.

Ext2 publishes each prepared edit under one cache publication gate, including
new data, allocation maps, indirect blocks and inode/namespace records. These
bytes may remain dirty; the mount-wide mutation generation records pending work.
A freed block cannot be reused within the same unpublished edit. Privilege bits
are removed from live inode state before replacement data is exposed. Ordinary
create/growth/truncate/unlink/rename/ACL changes do not force an edit-level fence.

### Write ordering and explicit sync

FAT32 retains data-before-metadata persistence for new allocations and synchronous
structural changes. Its pure overwrites can remain dirty. `FS_SYNC=1` retains the
synchronous ext2/FAT32 diagnostic policy. Pressure, page ownership transitions
and background writeback complete bounded I/O without device-cache fences on the
qualified storage backends. Explicit synchronization and structural FAT32 edits
still fence.

`O_SYNC` and `O_DSYNC` request full/data-integrity synchronization for that open
description; `F_SETFL` preserves those open-time flags. Ext2 synchronizes the
accepted prefix once per write call, outside publication locks; packed metadata can include
additional inode fields in data-only mode. Successful close of an ordinary FD is not fsync. A boot-started
background worker considers one backing object per 10 ms iteration, with bounded 128-page
completion batches and epoch revalidation outside the cache index lock. Reserved cache/request
resources remain available for writeback. Dirty versions survive concurrent flush.

`fsync`/`fdatasync` pass distinct intent through VFS. Buffered ext2 synchronizes
canonical data and per-inode allocation/inode dependencies, then fences once.
Unknown structural owners, retired pending ledgers and overflow require full
mount closure; directory sync retains that closure. Mapped sync uses the inode
closure. FAT32 and synchronous ext2 retain the narrower regular-file path
described below. Failures remain sticky; uncertain
writes are never silently replayed or reported clean. Publication errors poison
the mount and retain backing. Preparation failures publish nothing; large
operations may have completed valid batches before a later error.

### Closing a writable filesystem

Trusted `Filesystem::close()` performs ordinary busy-unmount admission under
namespace exclusion. Any open/cwd/image/orphan/child-mount pin returns `EBUSY`
before detachment or clean marking. Success flushes, records clean shutdown,
detaches and reclaims. `reset()` retains its separate lazy-detach ownership contract;
surviving references continue to pin the medium. The kernel power path also
freezes and closes writable mounts before ACPI reboot or shutdown. See [power control](power.md) and the [userspace unmount contract](mount-filesystems.md).

Neither filesystem has a journal. Runtime rename atomicity is **not power-loss
atomicity**. Mounts mark media dirty durably before mutation; an abrupt VM stop
leaves that flag set even after fsync. Dirty or uncertain media is refused, including
read-only admission in this initial strict profile. Run offline repair explicitly.
Touched metadata is checked, but admission does not substitute for a full fsck or
global cross-link scan of hostile media.

The boot clock interprets the CMOS RTC as UTC using a 1970–2069 pivot for century-less dates. Writable admission requires valid realtime. Ext2 persists unsigned 32-bit seconds and truncates nanoseconds. For subsequent clock adjustment, see the [clock API](fast-clock.md) and the [SNTP job](daemons.md).

## Separate root image and recovery

Install `e2fsprogs dosfstools mtools acl` in addition to the existing dependencies.
No command mounts a host filesystem, uses a loop device or writes a host block
device. The image tool refuses non-regular files and symlinks.

```sh
make run ROOT_DISK=1
make run-uefi ROOT_DISK=1
make root-check
make root-repair   # explicit offline e2fsck -fy on the data partition
make root-reset   # explicitly discard data and populate a fresh root
```

`ROOT_IMAGE` defaults to `build/data/root.img` across build variants. New
roots use 4 KiB blocks, 256-byte inodes and root-owned populated paths.
The default [ext4](ext4.md) profile includes metadata checksums, an internal
journal and fast commits. `ROOT_FS=ext2` selects the legacy
`filetype,ext_attr,sparse_super,large_file` feature set. Existing images are preserved by
ordinary builds and launches: rebuilding binaries does not update files already
on disk. `root-reset` is the explicit replacement operation. `make clean` removes
the build directory, including its default data image; back up data or choose an
external regular-file ROOT_IMAGE before cleaning.

Interactive launch holds the same exclusive sidecar lock as create/check/repair,
adds the reviewed isolated AHCI controller and verifies root-port ACS before boot.
QEMU's own image lock also remains enabled. This is not physical storage authority.
The first partition of the first reviewed data disk becomes the root; devfs mounts
at `/dev`, and the immutable original namespace mounts at `/recovery`.

Initial init
always uses the build-authenticated embedded backing. Ordinary disk shell/program
exec has no service role; controlled NIC launch retains the existing trust policy.
On disk profiles, embedded init reads the target fstab and runs the requested offline check
before root activation. Missing or unsupported roots and failures requiring manual repair
leave the embedded console available. See [boot checks](mount-filesystems.md#boot-and-recovery).

| Command | Root image behavior |
| --- | --- |
| `make demo` | Replaces `build/demo/data/root.img` on every successful build. This also applies to a custom `DEMO_ROOT_IMAGE`. |
| `make run ROOT_DISK=1` | Preserves the existing root. Use this for persistent data. |
| `make demo-check` | Checks the selected demo disk offline. Also rejects unclean filesystem state even if `e2fsck -fn` finds no structural errors. |
| `make demo-repair` | Explicit offline repair. Stop QEMU and back up valuable data first. Both offline targets honor `DEMO_BUILD_DIR` and `DEMO_ROOT_IMAGE`. |

The shared `embedded_images.def` inventory supplies every recovery program
and library. Before publishing a fresh image, the builder runs `e2fsck` and
uses a read-only `debugfs` session to compare file bytes, types, permissions,
ownership and literal symlink targets with the staging tree. Streaming regular
files avoids starting a host process per file. A failed check preserves the
previous image.

In-guest preen follows the root fstab pass. Use `shutdown` (or
`/recovery/bin/shutdown` for an older persistent root) to flush and mark
the filesystem clean before closing QEMU. `sync` alone leaves a live mount dirty.

## Validation

Host: `make test test-ext2-mutation test-fat32-mutation test-fat32-mutation-geometries`.
VM: `test-ext4-write`, `test-ext4-root`, `test-ext2-write`, `test-privileged-exec`, `test-fat32-write`, `test-disk-root`,
`test-root-recovery`, `test-root-shell`, each also with `-uefi`; select `IOMMU_TEST_VENDOR=amd|intel`.
Run VMs sequentially. Production and debug profiles retain serial, command, image
hash and independent e2fsck/fsck.fat/mtools evidence under BUILD_DIR. Recovery tests
use disposable copies, verify pass-zero refusal without writes and reboot through pass-one
repair to verify accumulated bytes. Read-only and service regressions remain
required. Emulator results do not qualify physical hardware or performance.

Format references: [Linux ext2 documentation](https://www.kernel.org/doc/html/latest/filesystems/ext2.html),
[extended attributes](https://www.kernel.org/doc/html/latest/filesystems/ext4/attributes.html),
and [Microsoft FAT specification](https://www.scs.stanford.edu/~zyedidia/docs/_other/fat.pdf).

Qualification on 2026-10-28 covered 16 production and 12 debug AMD/Intel
BIOS/OVMF cases, read-only/AHCI regressions, dirty-root repair/reboot, namespace
races and open-FD/image busy-unmount. Host-local reports are retained under
`build/filesystems-final/{matrix,regressions,last-checks}.json`, alongside disk
hashes, fsck output and verified service affinity. Required MWAITX and AUTO used
hardware helpers with zero PAUSE fallback; masked execution used no hardware.
These are functional emulator results. The single-data-disk shell target
checks real PS/2 input, Bash creation/redirection and independently read persisted
bytes. Root-image host tests check preservation, exclusive locks and rejection of
symlinks/devices/malformed partition bounds. No host block device is opened.


## Scoped regular-file fsync on already-durable mappings

Synchronous ext2 and FAT32 regular-file fsync complete that inode's canonical data before its
packed inode record or short directory entry. Unrelated dirty file data stays
pending; neighboring metadata in the same physical page may be persisted too.
This is the completion order for the call; background writeback may already have
persisted timestamps under the existing overwrite policy. It does not introduce
atomic overwrite recovery. The operation does not clear the filesystem-wide
deferred mutation generation.
Directory fsync and clean power-off retain full drains; default ext2 structural
publication itself is buffered.

V11's narrow path assumes allocation, size, freeing and namespace edits already
reached storage. Buffered ext2 instead enables `Domain::metadata_dependencies`
and records every attributed physical publication in its inode's bounded range
union. Required allocation/inode dependencies survive completion and reclaim
until successful sync. Untracked namespace/attribute changes, pending source
retirement and range overflow retain whole-mount fallback. See the
[synchronization contract](filesystem-sync.md) for the current closure and limits.
