# ext2

New root images use [ext4](ext4.md). Select `ROOT_FS=ext2` for a new
ext2 image. Existing volumes retain their format. Both backends share
the inode, permission and page-cache machinery.

The ext2 backend exposes regular files, directories, hard links and symlinks through the kernel VFS. It imports UID, GID, mode, link count, allocated sectors and second-resolution timestamps. This page covers on-disk admission and lookup. The read-only fixture mounts a disposable partition at `/mnt`.

For creation, ACL inheritance, set-ID execution and disk-root policy, see [writable filesystems](writable-filesystems.md). For selecting or unmounting a partition, see [mount administration](mount-filesystems.md). [Disk execution](disk-exec.md) explains how an executable retains its backing. The [N100 report](n100-hardware.md) records writes that survived clean reboots on its existing volume.

## Format admission

`ext2::Volume` operates on stable `partition::Reader` bytes and caller-owned
`Workspace`. The workspace must outlive the volume; open may overwrite it on
failure and must not share it with a live volume. Publication occurs only after
geometry, metadata extents and the root inode validate. Concurrent reads use
independent local scratch. The VFS owner places the workspace on the heap.

| On-disk property | Mount admission |
| --- | --- |
| Revision and geometry | Linux ext2 revision 0 or 1, 128- or 256-byte inodes, and 1-, 2- or 4-KiB blocks. The filesystem block must be at least the device's logical sector size. |
| Optional features | Accept `ext_attr`, `filetype`, `sparse_super`, `large_file`, `resize_inode` and `dir_index`. Reject unknown bits even in the compatible set. |
| Unsupported layouts | Journals and journal recovery, extents, metadata checksums, fragmentation, inline file data and other ext4 features. |
| Clean state | Require a clean superblock and an empty orphan chain, including for read-only admission. |

Use explicit formatting options rather than distribution defaults:

```sh
mke2fs -t ext2 -F -b 1024 -I 256 \
  -O none,filetype,ext_attr,sparse_super,large_file IMAGE
```

The command is a format example, not an ordinary Tunix build step. Tests create
throwaway images; normal builds never format a user's persistent image.

Mount geometry is allocated from the validated on-disk block-group count.
Group metadata must fit in its own group,
exclude primary/backup superblock and descriptor extents, avoid overlap, and be
marked allocated. File maps cannot reference those structural metadata extents
or unallocated blocks. Direct, single-, double- and triple-indirect reads check
each visited pointer and reject cycles along that path. Holes return zeroes only
for regular files; directory/symlink holes fail.

Inode flags and sizes must fit
the supported representation. The directory size follows the 32-bit on-disk
length and the addressable block tree. Record sizes,
boundaries, names, inode references and type agreement are checked. Linear lookup scans
the whole directory; indexed lookup searches the checked hash bucket and its
collision continuation. Both refuse duplicate matching names. HTree validation
uses a bitmap sized to the checked logical block count.

This reader is not fsck. It does not exhaustively walk unused indirect branches,
prove global single ownership of all data blocks, or reconcile every free-space
summary. Structural corruption encountered during lookup/read fails with an
error. Offline e2fsck remains the repair tool. Stable views exclude Tunix raw
mutation but do not protect against an external host writer changing an image.
Live qualification uses 512-byte logical sectors; 4-KiB filesystem blocks are
independent of a device's logical sector size.

## Resize metadata and indexed directories

`resize_inode` admission preserves the existing filesystem layout; Tunix does
not implement online resizing. Mount validates inode 7's double-indirect page,
reserved primary/backup group-descriptor blocks and allocation bits. These
extents and the indirect page are excluded from ordinary file/xattr/pointer
references, allocation and freeing. Inode 7 remains inaccessible through VFS.
Ordinary mutations preserve its bytes and reserved descriptors.

`dir_index` permits both linear and indexed directories. The HTree implementation
adapts pinned FreeBSD code (provenance and notices in
`third_party/freebsd-ext2/`) to Tunix's
checked reads and prepared writes. It supports legacy, half-MD4 and TEA hashes,
signed/unsigned name bytes, filesystem seeds, collision continuation, and a root
with at most one internal index level. The existing 16-MiB directory cap applies;
ext4 `large_dir`, checksums, encryption and case folding are not admitted.

Before using an imported index, validate node limits/order, unique block coverage,
leaf records and hash placement. This prevents an index from hiding duplicate
names in an unreferenced or incorrectly routed leaf. Successful proof is cached
in 64 bounded atomic slots by inode/size. Concurrent immutable readers may replace
entries; misses revalidate.

Structural mutation holds exclusive mount lifecycle
admission and withdraws the affected directory's proof before publishing its inode,
including same-size edits and inode retirement. Unrelated file writes and other
directories' edits retain the proof. This uses existing lifecycle exclusion as the
version boundary rather than adding a second per-directory generation counter.
If structural mutation becomes concurrent with lookup, publication must gain a
version/revalidation protocol before relaxing that exclusion.

Each prepared edit uses separate proof slots, cleared when staged bytes change
and discarded when the edit retires. Borrowed scratch is cleared on entry; an
owner-local occupancy flag avoids clearing an already empty table on every dirty
stage. Publishing a new private proof re-enables invalidation. A proof of
unpublished or failed staging can never enter the committed cache. Cache collisions cause revalidation, never
cross-inode reuse. No proof-cache lock spans backend I/O. The VFS still takes its
cache-domain gate during directory walks; parallel host readers qualify the
reader/cache implementation, not parallel VFS throughput.

### Directory operations

| Operation | HTree behavior |
| --- | --- |
| Lookup | Search the selected leaf and every same-hash continuation leaf. |
| Readdir | Preserve physical byte cookies. Skip index metadata, including internal nodes encoded as unused directory records. |
| Grow a linear directory | Convert a full one-block directory when it needs another block. Keep larger imported linear directories readable and writable in their original layout. A safe conversion may exceed the 64-page edit budget and would need a separate rebuild and publication path. |
| Insert | Compact or split leaves, split internal nodes and promote a full root as needed. Preserve the indexed-inode flag. |
| Delete | Preserve valid empty leaves and hash boundaries. Index shrinking is unsupported. |
| Cross-directory rename | Update `..` through the same staged mutation as the index changes. |

All changes fit the existing 64-page prepared-edit budget. Preparation failure
publishes nothing; publication failure poisons the mount and retains backing.
This preserves ext2's dirty/flush/clean-close contract, without claiming journaled
crash atomicity. Block allocation and record packing do not borrow userspace
buffers or require SIMD. Directory sorting/splitting scratch lives in the mount's exclusive structural
workspace; concurrent regular-file sessions each own separate staging. See
[operation locking](vm-cache.md).

`make test-ext2-index` requires e2fsprogs and checks all six hash variants against
`debugfs`, independent `e2fsck -D` indexes, conversion/growth/rename/unlink, malformed
metadata, reserved-byte preservation and failed-publication containment. Fixtures
cover 1/2/4-KiB blocks and 128/256-byte inodes; final images must pass offline
`e2fsck`. Use `EXT2_INDEXED=1` with `test-ext2-write[-uefi]`, `test-nvme-ext2[-uefi]`
and `test-ext2-io[-uefi]` to exercise these features through real protected I/O.
All test images are disposable regular files. Physical writes remain separately
gated; feature admission alone grants no disk ownership.

## Permissions and ACLs

On read-only mounts, published inode metadata is immutable for the admitted media epoch. The common
VFS permission path calls the backend's cached authorization function for search,
open, access/faccessat, chdir/fchdir and executable access. No ACL lookup requires
I/O, allocation or a long-held descriptor lock after inode publication. Access
uses real IDs unless AT_EACCESS is selected; open/search use effective IDs and
supplementary groups. Already opened descriptors keep their admitted rights.

`security::PosixAcl` evaluates the POSIX.1e draft access classes in this order.

| First matching class | Decision |
| --- | --- |
| File owner | Use the owner entry. |
| Named user | Apply the ACL mask to that user's entry. |
| File group or named groups | Apply the mask. One matching group entry must grant the whole request. Permissions from multiple entries do not add together. |
| Other | Use the other entry only when no earlier class matched. |

An insufficient match denies the request. The root override retains the
execute-bit requirement for regular files.

The ext2 version-1 encoding is decoded from external xattr blocks and from the
inode-body representation produced by e2fsprogs. Entry counts and value extents
follow the validated filesystem geometry. Exact shared value extents are
accepted. Partial overlaps, duplicate ACLs and malformed values fail validation.
ACLs require canonical tag order, sorted unique named IDs and consistent mode
bits. Malformed ACLs fail inode admission. Parsed entries allocate to the
validated size. Inode snapshots share large ACLs until a chmod or inheritance
operation needs private editable entries.
[Linux ext2 ACL decoding](https://github.com/torvalds/linux/blob/v6.12/fs/ext2/acl.c)

Writable mounts implement default ACL inheritance on directories. Symlinks and
non-directories are rejected where the requested ACL type is inapplicable.
Ext2's available xattr space sets the on-disk value ceiling. The native
entry-vector API follows Linux's 64 KiB serialized xattr ceiling, and libc
allocates ACL entries and text dynamically. The original 64-entry syscall
envelope remains usable for old callers and returns ERANGE for a larger ACL.
External value blocks, multi-block xattrs, unknown ACL versions and generic
get/setxattr remain unsupported.
[Linux xattr limits](https://github.com/torvalds/linux/blob/v6.12/include/uapi/linux/limits.h)

## Namespace, symlinks and lifetime

Names are case-sensitive byte strings, with NUL and `/` forbidden within a
component; no Unicode folding or normalization is performed. Inodes are interned
by disk inode number in a 64-bucket cache, preserving hard-link identity. The
mount-local shrinker retires cache-owned names and clean, unreferenced inodes
at the runtime metadata targets. Dirty files, open descriptions, mapped files
and mount covers can temporarily keep more identities resident. A cache
allocation failure reports ENOMEM. Dentries own parent/inode pins.
Directory ancestor cycles are refused. Dot entries come from VFS ancestry,
not untrusted on-disk parent pointers.

Read-only and writable mounts cache stable dentries for lookup and mount covers,
including devfs and recovery on the disk root. The ext2 root can be mounted over an embedded/managed directory.
Only regular files, directories and symlinks are admitted. Special disk nodes do
not grant device access and are refused rather than dynamically instantiated.

New symlinks keep the target and its terminator within one filesystem block,
matching [Linux ext2](https://github.com/torvalds/linux/blob/v6.12/fs/ext2/namei.c#L147-L180).
Short targets fit inline. The shared resolver allows at most 40 expansions and
walks each target independently of the unconsumed suffix. Relative targets
start at the containing directory; absolute targets start at the VFS root.
Each expanded component receives the normal search-permission check. O_NOFOLLOW
rejects a final link with ELOOP; fstatat/faccessat support AT_SYMLINK_NOFOLLOW.
Exclusive creation checks an existing final link without following it. Libc
provides readlink/readlinkat and symlink/symlinkat; creation requires a writable mount.

Capability-mode directory delegation retains its existing strict policy: both
literal paths and every expanded target reject absolute paths and any `..`
component with EPERM, including otherwise harmless internal parent traversal.
Relative links without those components work through the delegated directory.
The topology read lease prevents rename/mount changes throughout resolution;
symlink buffers are heap-backed and allocated only when needed.

`ext2::Filesystem` owns the slice, workspace and mount. Its lifecycle requires
external serialization. Reset detaches, closes new inode publication and retires
cache references outside the index lock. Existing files remain readable and keep
media write exclusion until final reclamation. File reads use the shared VFS
offset reservation. Dup and fork share an offset without holding the position
mutex across I/O or checked user copies.

For directory reads, ext2 and ext4 validate the HTree once per batch. Under
the directory read lease, a scan reuses one filesystem block for headers and
names, verifying checksums where enabled. Each child still needs a valid inode
and matching type. The scan ends before the VFS copies results to the caller.
Only the physical byte cookie survives into the next batch.

Mode/ACL checks authorize disk execution through owning immutable snapshots.
Set-ID bits are suppressed on the default nosuid mounts. Explicit non-nosuid
mounts use the secure privileged-exec contract; disk execution never grants roles.
Ordinary read-only opens and stat must not be mistaken for an executable snapshot or privilege transition.

## Validation

Install `e2fsprogs acl` alongside the existing tools. Tests use ordinary temporary
files, mke2fs/debugfs and offline e2fsck; no mounts, loop devices or host-disk writes.

```sh
make -j8 test test-ext2 check-gpr
make -j8 test-ext2-io IOMMU_TEST_VENDOR=amd
make -j8 test-ext2-io-uefi IOMMU_TEST_VENDOR=amd
make -j8 test-ext2-io IOMMU_TEST_VENDOR=intel
make -j8 test-ext2-io-uefi IOMMU_TEST_VENDOR=intel
```

Run VMs sequentially. `test-posix-acl` is a production-helper sanitizer test in
`make test`. `test-ext2` is explicit because it requires external tools; it covers
three block sizes, both inode sizes, inline/external ACLs, hard links, sparse and
indirect reads, inline/block symlinks, high uid/gid bits, malformed superblocks,
metadata references, pointer cycles, directory records, ACLs and read failures.
Fixture source and output stay under BUILD_DIR. A fixture-only e2fsck repair
reconciles debugfs-created sparse-file bookkeeping before a clean read-only check.

The live targets build EXT2_TEST=1/AHCI_BOOT=1/AHCI_TEST=1, SELF_TESTS=0,
SCHED_DEBUG=0 and BASH=0 images. They exercise retained-file/media lifetime,
userspace reads/seek/readdir, duplicate offsets, hard-link identity, imported
ownership, ACL-based search/open/access/chdir, real/effective IDs, confined link
refusal, malformed-exec rollback and image/media lifetime. NIC, keyboard/SCI and unchanged disk hashes remain
required. These are emulator functional checks, not hardware or performance
qualification. Evidence is retained under `build/ext2/results` and
`build/ext2/checkpoint`; inspect completed return codes before interpreting a run.

Format references: Linux's [superblock](https://www.kernel.org/doc/html/latest/filesystems/ext4/super.html),
[inode](https://www.kernel.org/doc/html/latest/filesystems/ext4/inodes.html) and
[xattr](https://www.kernel.org/doc/html/latest/filesystems/ext4/attributes.html)
documentation describes the shared disk fields. The admitted feature set above
is Tunix-specific; those references do not imply ext4 support. The Linux
[ext2 ACL layout](https://github.com/torvalds/linux/blob/v6.17/fs/ext2/acl.h) and
[ACL permission implementation](https://github.com/torvalds/linux/blob/v6.17/fs/posix_acl.c)
provide interoperability references, not Tunix service or mount authority.

Validated on 2026-10-28: full host suite/GPR audit; 1/2/4-KiB blocks and
128/256-byte inode fixtures under sanitizers; four AMD-Vi/VT-d BIOS/UEFI
production profiles; an AMD-Vi debug boot; four-CPU userspace, FAT32, Bash and
UEFI/framebuffer keyboard regressions; required MWAITX/AUTO/masked services.
Required MWAITX recorded actual hardware attempts and zero PAUSE fallback.
Completed reports are `build/ext2/checkpoint/results.json`, `final.json` and
`debug.json`, with separate affinity reports and per-profile serial/hash evidence.

Filesystem blocks must be at least as large as the device's logical sector size.
Thus 1/2-KiB blocks work on 512-byte logical sectors, including 512e devices, but
are refused on native 4-KiB-sector devices. Physical-sector size does not replace
the logical-sector size for this admission check.

## HTree validation cost (V8)

`make test-ext2-index` constructs 3,000-entry directories with e2fsprogs across
1/2/4-KiB blocks, 128/256-byte inodes and all admitted hash variants. The production
reader records cold/warm backend-call counts and timings for 800 serial versus
four-thread lookups. It checks proof retention across unrelated writes/child
edits, same-size rename invalidation, failed edits, conversion, splits, deletion,
corruption rejection and independent e2fsck/reindex. Reports are under
`build/tests/ext2-index-matrix/*/test.log`.

Read counts measure calls into the fixture's RAM backend, not device commands.
Host timings include sanitizers and instrumentation and are not pinned kernel
throughput benchmarks. Live indexed ext2 fixtures separately qualify cache/VFS
integration and persisted bytes. Wider VFS lookup concurrency remains future work.

## Allocation locality and bounded runs

Regular writes allocate contiguous missing-block runs, bounded by their sixteen
filesystem-block byte budget (seventeen touched blocks for an unaligned write).
Each run stages one bitmap slice and one accounting delta. Indirect blocks remain
separate allocations. New allocations are fully initialized before publication.
Aligned full-block writes supply every byte directly; partial data writes and metadata allocations
retain zero initialization. Legacy synchronous edits persist initialized data
before reachability metadata; buffered edits retain explicit-sync semantics;
pre-publication failure discards every staged allocation. Existing full-disk,
reserved-space, ordered group leases and poisoned-publication rules still apply.

Each allocation group retains eight advisory inode windows in mount-owned memory,
shared by operation-local sessions and protected by the group lease. Windows cover
free placement opportunities, not allocated blocks, quota or promised capacity.
Hash collisions evict hints; low-space fallback ignores them before reporting
ENOSPC. Bitmap checks remain authoritative after eviction, failed preparation or
inode-number reuse. The inode's last successful allocation group guides later
writes; neither it nor windows are serialized on disk. Window storage is bounded
at 128 KiB per geometry workspace and cleared when a writable mount opens.

`fs.ext2.reservation_blocks` controls new data windows (default 64, range 0–256).
Zero bypasses windows for data placement without changing allocation semantics;
metadata allocation can still avoid retained hints. Positive settings renew a
window at the next allocation. Hints may survive truncate/unlink until reuse or
eviction, but never prevent allocation or retain disk capacity. This is not
preallocation or delayed allocation.

A 128-slot bounded hash indexes the operation's 64 staged pages, avoiding repeated
linear scans. The staging payload, publication limits and scratch ownership stay
unchanged. No workspace/cache pointer survives its operation lease.

## Range mapping and metadata reuse

Ext2 implements the generic VM range/hole backend described in [VM/cache](vm-cache.md).
It returns up to 64 KiB of a contiguous run, including explicit sparse ranges and
holes in the rounded EOF page. Lookahead failure shortens a validated prefix;
demand at the failing block still returns the error. Indirect ancestors remain
checked against cycles, allocation bitmaps and structural-metadata exclusion.

An admitted read walk owns four 256-byte metadata windows and a validated leaf
(or missing-subtree) cursor. These local snapshots expire at the end of the call;
they do not hold physical-cache content locks across other acquisitions. Following
a leaf still validates each data block and checks ancestor aliases. Generic inode
range generations handle reuse across calls, including truncate, hole fill and
inode retirement.

Mutations instead retain four references into their existing private staged
bitmap/indirect blocks. Group leases protect those blocks through publication;
patches update the referenced bytes, so subsequent validation sees allocation/free
changes immediately. Edit begin/end clears all references, including failed
preparation, ordered-group retry and workspace reuse. No staged proof enters the
committed inode range cache. Group descriptors share disk blocks, while leases
cover individual groups. On first access under a new group lease, a transaction
refreshes that descriptor if a neighbour previously staged the block. Both its
edit and comparison baseline then include any intervening allocation. Staged
blocks track sampled descriptors locally. Only writable mounts allocate lock
and locality state. A session records only the groups it visits, grows its
lease list between attempts and reacquires in ascending order.

A write cursor discards its missing/leaf path before
allocating pointers; existing mapped blocks use the already-validated result
instead of walking the same chain again through `ensure`.

Host tests compare run bytes with tool-generated files, check bounded metadata
reads, sparse/triple-indirect maps, failed lookahead and cyclic pointers. Mutation
and concurrent group tests retain offline fsck and retry/failure coverage. Live
VM cache tests cover range reuse, changed physical mappings and invalidation even
when retirement fails because a page remains pinned.
`test-ext2-large-geometry` crosses 1,024 groups, and
`test-ext2-large-directory` looks up and inserts entries in a standard-tool HTree
larger than 16 MiB. Both verify the resulting image with e2fsck.


## Canonical data publication

Regular writes and truncate-tail updates prepare full logical page images through
`partition::Writer`'s optional page callbacks. Ext2 owns allocation/layout and
partial-block preservation; generic `file_pages::WriteBatch` owns reservation,
reclamation, alias activation and cancellation. Data publishes directly into the
inode cache, including when files exceed residency capacity. Metadata remains in
the physical cache, with existing group leases and record-level publication.
See [VM cache](vm-cache.md) for the prepare/publish/finish contract. Host sinks
without page callbacks retain physical byte publication for format tests.

### Native ext2 utilities

The e2fsprogs package installs `mkfs.ext2`, `fsck.ext2`, `tune2fs`,
`e2label` and `dumpe2fs` under `/usr/sbin`. Use `mke2fs -t ext2 -L TUNIX
tunix:disk1p1` to format an unmounted partition. The default profile uses
4-KiB blocks, 256-byte inodes, extended attributes, directory indexing and the
reserved resize inode. `dumpe2fs -h` shows the resulting features.
`e2fsck -fn` forces a read-only check. Run repairs offline and inspect the
exit status (0 clean, 1 corrected, 4 errors left). A raw writer requires
storage-srv admission. The kernel continues to own mounted data, the page
cache and actual block I/O.
