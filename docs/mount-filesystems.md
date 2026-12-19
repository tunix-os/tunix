# Mount administration, fstab and disk space

The kernel owns VFS, filesystem, cache and block IO. Native `mount`, `umount` and
`df` use typed namespace operations; they need no `/proc`, mtab or filesystem
service. The same binaries are installed in `/bin` in recovery and on new
disk roots. Existing disks require an explicit installation update.

## Commands and startup

```
mount
mount -t ext4 -o rw,nosuid,nodev,data=ordered disk0p2 /mnt/data
mount -t fat32 -o ro,noexec LABEL=SHARED /mnt/shared
mount /mnt/data
mount -a
umount /mnt/data
df -hT
df -kP /home
df -i
```

Create target directories before mounting. Source resolution performs an
administrative probe. Passive `lsblk` observation and raw disk I/O authority
are separate operations.

| Source spelling | Identity used |
| --- | --- |
| `diskNpM`, `tunix:diskNpM` | Registered disk and partition, using the same zero-based disk and one-based partition numbers as `lsblk`. |
| `UUID=`, `tunix:<uuid>` | Filesystem identity. Reformatting can change it. FAT uses the eight-digit volume serial with a hyphen. |
| `LABEL=` | Exact filesystem label. |
| `PARTUUID=` | Partition-table identity. GPT uses canonical GUID text; MBR uses the disk signature and two hexadecimal partition digits. |

Ambiguous selectors fail.

Supported options are `ro/rw`, `nosuid/suid`, `noexec/exec`, `nodev/dev`,
`auto/noauto`, `nofail/fail` and `defaults`. Journaled ext4 also accepts
`data=ordered|writeback|journal`, `fast_commit`, `nofast_commit` and
`commit=N`. See [ext4 journal policy](ext4.md#journal-policy). Unknown
options fail. Ext2 and ext4 store ownership, modes and ACLs. FAT uses
a synthetic policy.
Forced/lazy unmount, remount, loop images and bind subtrees are not provided.
The existing shared/slave propagation graph applies to attachment edits;
propagation configuration remains a trusted kernel API.

`/etc/fstab` has six whitespace-separated fields:

```
# source       target     type  options                  dump pass
tunix:9ab6cf97-de52-4bf1-8a6b-1200ee066002 / ext4 rw    0    1
UUID=<uuid>    /mnt/data  ext2  rw,nosuid,nodev           0    2
LABEL=SHARED   /mnt/share fat32 ro,noauto,nofail          0    0
```

Octal escapes such as `\040`, `\011` and `\134` encode field contents. A comment
begins with `#` after whitespace. The kernel charges the boot snapshot to the
caller's metadata budget using the inode size under the same read lease.
The parser grows with the input and validates the entire table before any edit.
Duplicate targets, allocation failure and invalid fields reject the table.
The fifth field is reserved for dump. The sixth selects the boot-time check pass.

| Pass | Boot behavior |
| --- | --- |
| 0 | Skip the general check. A writable ext4 mount still needs journal recovery. |
| 1 | Conventional for root. When enabled, root is checked first. |
| 2 | Conventional for other automatic mounts. |
| Other positive values | Schedule nonroot checks by ascending pass number. Checks within a pass run serially. |

`noauto` skips the volume. A failed `nofail` check skips its mount but permits
boot to continue. Manual mounts skip full checks. A writable ext4 mount
that needs replay can run `e2fsck -p -E journal_only` through a separately
authorized storage session and retry the refused mount.

### Boot and recovery

GRUB's Multiboot2 `root=UUID=...` (or another mount selector) locates the
filesystem containing `/etc/fstab`. Without a locator the disk-boot profile
supplies a controller/unit/partition. The reviewed physical NVMe profile also
requires its authorized partition and device to match. Generated roots contain
their own filesystem UUID and a pass-1 root row. The native installer writes
the destination UUID after formatting.

| Stage | What init does |
| --- | --- |
| Read policy | Signed init starts from embedded recovery. The kernel reads the candidate’s regular `/etc/fstab` through a temporary view. With an outstanding ext4 journal the checker first replays into private pages so the policy reflects committed changes. |
| Check identity | Parse the complete table and require the root selector to match the admitted media. A legacy table without a root row can select the profile's ext2 root with pass zero. |
| Check root | Run embedded `e2fsck -p` on an exclusive partition-relative descriptor for a requested check. For pass-zero ext4 use journal-only recovery. Read the recovered ext4 table again before activation. |
| Publish root | Activate the configured root with devfs at `/dev` and the embedded tools at `/recovery`. Only a successful activation selects disk services. |
| Check secondary mounts | Run embedded `e2fsck` or `fsck.fat` according to the pass and options. Check the active root before touching another disk. |

Mount authority alone cannot open the boot checker descriptor. Signed init
opens it CLOEXEC and enables inheritance for the checker child. Overlapping
mounts and raw writers are excluded until the descriptor retires.

| Check or admission outcome | Boot action |
| --- | --- |
| Clean or safely corrected | Continue to mount. |
| e2fsck requests reboot | Invoke the normal reboot path. |
| Root table unreadable, selector ambiguous, operational failure or manual repair required | Keep the embedded console available for recovery. |
| Required secondary check fails | Suppress optional services. Previously successful mounts stay available. |
| Optional (`nofail`) check fails | Skip that mount and continue. |

## Native authority and publication

`<tunix/mount.h>` selects the versioned `TU_MOUNT_CONTROL` ABI. OPEN returns a
mandatory-CLOEXEC descriptor bound to the original namespace, root and target
subtree. Only unconstrained effective-root callers and the signed init role can
mint ambient authority; other signed roles cannot infer it from UID 0. ADD,
REMOVE and DELEGATE rights are independent from namespace inspect/copy/join.
NARROW retains or reduces the volume scope, subtree, rights and allowed policy
mask. Ordinary duplication and SCM_RIGHTS cannot amplify the immutable grant or
outer descriptor rights. Capability confinement prevents ambient minting while
preserving explicitly delegated authority.

Public mount flags use the same bit layout as `statvfs`/`tunix_fs_info`.
Delegated boundaries identify directory objects and follow their identity through
renames, like retained directory descriptors.

`allowed_options` is the mask of restrictions the recipient may omit. Zero
forces readonly/nosuid/noexec/nodev; all four bits permit normal explicit policy
choices. Existing ancestor/backing restrictions remain additive. The target is
resolved with current credentials, then the exact retained boundary is checked
again inside atomic publication. Renames cannot move a prepared target outside
the grant unnoticed. IDs and source strings alone never authorize an edit.

Preparation, allocation, parsing and synchronization run outside topology locks.
Existing ordered propagation transactions publish all recipients together or
return an error with none published. Preparation can mark a filesystem dirty;
failed publication cleans up its private backing but is not a promise of zero
physical IO. Dirty/unsupported filesystems are refused rather than repaired.

SNAPSHOT returns a readonly, mandatory-CLOEXEC FD containing fixed
`tunix_mount_record` rows for the calling namespace. Attachment identity, target,
filesystem and policies are captured coherently. A partition-backed row names
the disk and partition selected at admission. Other rows use their backend
name. Rows retain no live attachment pins and cannot make unmount busy.
CHECK validates an existing attachment's source/type and a selected policy mask.

### Observing topology changes

1. Open `TU_MOUNT_WATCH` with `handle=-1` **before** reading the initial
   `TU_MOUNT_SNAPSHOT`. The nonblocking descriptor retains that namespace
   and grants no mount or namespace-entry rights.
2. On `POLLIN`, read one `uint64_t` revision. A successful read acknowledges
   all changes through that revision. Duplicates share a cursor. An empty
   cursor returns `EAGAIN` and failed copyout leaves the change pending.
3. Read a fresh snapshot. Changes racing this step leave the watch readable.
   Reopen after switching namespaces. The watch closes on exec.

[GIO volume discovery](gvfs.md) uses this sequence alongside the device
catalog. It does not need a periodic scan of every partition.

### Detaching a filesystem

Normal unmount rejects open paths, cwd, images, nested mounts and concurrent
walks in each affected propagated attachment. Final backing admission also
checks retained inode/VM ownership. A sibling attachment remains usable. A
migratable retirement worker closes managed filesystem owners only after every
actual view, including detached foreign directory views, has retired. No disk
wait or final backend destruction runs under topology exclusion. Explicit
synchronization errors before detach preserve publication; uncertain final media
cleanup keeps the failed media claim rather than authorizing reuse.

## Shared media and statistics

A physical-medium session owns one validated partition catalog, metadata-cache
identity and write epoch. Disjoint volume leases coexist, while overlapping
leases and raw whole-medium writers are excluded. Compatible repeated mounts
share one filesystem/inode cache. Dynamic disk backings use a common nonrecycled
identity allocator, so repeated filesystem mount cycles cannot collide across
filesystem types. Readonly aliases of writable backing are
attachment restrictions; upgrading an initially readonly backing requires a
future remount implementation. Managed instances are bounded to 32, in addition
to the namespace/view, descriptor, memory and writable-power registry quotas.

Each writable inode domain contributes sector ownership to a sorted interval
router under the physical writeback gate. Disjoint partitions can share a 4-KiB
cache page without exposing or overwriting each other's canonical sectors.
Final medium retirement withdraws the router before releasing the epoch.
Transient destructor close refusals retain a lease for retry at the next explicit
probe/open; they do not turn healthy media into a permanent failed state.
Synchronization may fence the whole device, but cache flushing never discards a
sibling filesystem's dirty bytes. Physical transport/cache failures remain
medium-wide. Hotplug and external writers are outside this ownership model.

`df` uses `statvfs` and the namespace snapshot without forcing writeback. Ext2
and ext4 available blocks exclude reserved space even for root. FAT reports allocatable
clusters and actual free clusters: writable counts are maintained by the
mutator; readonly mounts scan the FAT once and cache the result. FAT has no fixed
inode pool, represented by `UINT64_MAX` and displayed as unavailable. Unsupported
pseudo-filesystems are skipped by default; `df -a` displays unavailable columns.
`-h`, `-k`, `-P`, `-i`, `-T` and pathname operands are supported. `-P` uses
512-byte units unless an explicit unit option is supplied.

## Validation

`test-fstab` runs the production parser under ASan/UBSan. `test-partition-io`
checks shared epochs, overlap refusal, retained read-only slices and two canonical
domains on opposite sides of a shared physical page, with host byte comparison.
`test-mount-fs[-uefi]` uses a disposable ext4/FAT32 disk (or ext2/FAT32 with `ROOT_FS=ext2`). It exercises
startup UUID/LABEL resolution, noauto/nofail, repeated mount -a, backing reuse,
capability attenuation, confinement, busy refusal, readonly policy, df and
persistent reopen.

Host e2fsck/fsck.fat and direct payload reads verify results.
`test-ext4-root[-uefi]` covers crash recovery in each data mode, pass-zero
replay and a journaled change to the root selector. See the
[recovery matrix](ext4-validation.md).

`test-boot-fsck[-uefi]` additionally starts with unclean ext2 and FAT32 volumes and exercises the embedded checkers. `test-root-recovery[-uefi]` checks dirty-root repair and persistence. It also verifies that pass-zero and mismatched-root refusals preserve both disks.
All fixtures operate on regular temporary files and never format host disks.

The 2026-11-14 Ryzen/KVM qualification passed Intel and AMD IOMMU fixtures,
BIOS/UEFI mounts, LTO/non-LTO builds, host sanitizers, required MWAITX and
AUTO/masked service execution, and ext2-root BIOS/UEFI reboot/shutdown/button
regressions. Read-only ext2/FAT32 lifetime fixtures also passed with unchanged
host disk hashes. The shared-page test injects both a refused fence and a refused
owner release, verifying retry without poisoning and catalog withdrawal before
raw ownership resumes.
