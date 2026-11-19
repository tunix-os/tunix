# Mount administration, fstab and disk space

The kernel owns VFS, filesystem, cache and block IO. Native `mount`, `umount` and
`df` use typed namespace operations; they need no `/proc`, mtab or filesystem
service. The same binaries are installed in `/bin` in recovery and fresh ext2
roots. Existing disks require an explicit installation update.

## Commands and startup

```
mount
mount -t ext2 -o rw,nosuid,nodev disk0p2 /mnt/data
mount -t fat32 -o ro,noexec LABEL=SHARED /mnt/shared
mount /mnt/data
mount -a
umount /mnt/data
df -hT
df -kP /home
df -i
```

Create target directories beforehand. Sources are registered `diskNpM` or `tunix:diskNpM` names
(the same zero-based disk/one-based partition naming as `lsblk`), filesystem
`UUID=`, filesystem `LABEL=`, or `PARTUUID=`. GPT GUID text uses canonical endian
formatting. `tunix:<uuid>` is the native spelling of `UUID=<uuid>` and identifies
the filesystem. Reformatting can change it. MBR PARTUUID uses the disk signature
and two hexadecimal partition digits. FAT UUID uses its eight-digit serial with a hyphen. Labels match exactly;
ambiguous selectors fail. These selectors authorize no raw `/dev` disk IO.
Source resolution is an explicit administrative probe, unlike passive `lsblk`.

Supported options are `ro/rw`, `nosuid/suid`, `noexec/exec`, `nodev/dev`,
`auto/noauto`, `nofail/fail` and `defaults`. Unknown options fail. Stored ext2
ownership/modes/ACLs remain authoritative; FAT uses its existing synthetic policy.
Forced/lazy unmount, remount, loop images and bind subtrees are not provided.
The existing shared/slave propagation graph applies to attachment edits;
propagation configuration remains a trusted kernel API.

`/etc/fstab` has six whitespace-separated fields:

```
# source       target     type  options                  dump pass
tunix:9ab6cf97-de52-4bf1-8a6b-1200ee066002 / ext2 rw    0    1
UUID=<uuid>    /mnt/data  ext2  rw,nosuid,nodev           0    2
LABEL=SHARED   /mnt/share fat32 ro,noauto,nofail          0    0
```

Octal escapes such as `\040`, `\011` and `\134` encode field contents. A comment
begins with `#` after whitespace. Files are bounded to 64 KiB/128 entries. The
shared parser validates every entry, option and numeric field before any edit.
Duplicate targets fail. The fifth field is reserved for dump. The sixth field
controls boot checking. Zero skips it, one is conventional for root, and two
is conventional for other automatic mounts. Root is checked first when enabled.
Other positive pass numbers run in ascending order, serially within each pass.
`noauto` skips the volume. A failed `nofail` check skips its mount but permits
boot to continue. Manual `mount` and `mount -a` do not run repairs.

### Boot and recovery

GRUB's Multiboot2 `root=UUID=...` (or another mount selector) locates the
filesystem containing `/etc/fstab`. Without a locator the disk-boot profile
supplies a controller/unit/partition. The reviewed physical NVMe profile also
requires its authorized partition and device to match. Generated roots contain
their own filesystem UUID and a pass-1 root row. The native installer writes
the destination UUID after formatting.

Signed init starts on the embedded filesystem. The kernel reads at most 64 KiB
from the candidate's regular `/etc/fstab` through a temporary read-only ext2
view, retaining layout and metadata validation even on an unclean volume.
Init parses the whole file and checks that the root row identifies the admitted
candidate. Its embedded, statically linked `e2fsck -p` performs safe repairs
through an exclusive partition-relative descriptor. Then the kernel publishes
the root with its configured options, devfs at `/dev`, and embedded tools at
`/recovery`. Legacy tables without a root row keep pass zero and the profile's
ext2 root. Init uses the outcome of activation to select disk services.

Secondary ext2 and FAT32 checks use the embedded `e2fsck -p` and `fsck.fat -a`
before mounting. Mount authority alone cannot open a check descriptor. Signed
init opens it CLOEXEC, the checker child enables inheritance for this descriptor,
and its lifetime excludes overlapping mounts and raw writers. A clean or
corrected result allows mounting. An ext2 reboot request invokes the normal
reboot path. An unreadable root table, ambiguous source, operational failure
or problem requiring manual repair goes to the embedded console. Required
secondary failures also suppress optional services. Existing successful mounts
remain available; the host's offline repair tools still work.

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
filesystem and policies are captured coherently. Source names are separately
sampled advisory catalog observations; absent source metadata falls back to the
backend name. Rows retain no live attachment pins and cannot make unmount busy.
CHECK validates an existing attachment's source/type and a selected policy mask.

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
identity allocator, so repeated FAT/ext2 mount cycles cannot collide across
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
available blocks exclude reserved space even for root. FAT reports allocatable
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
`test-mount-fs[-uefi]` uses a disposable ext2/FAT32 same-disk fixture. It exercises
startup UUID/LABEL resolution, noauto/nofail, repeated mount -a, backing reuse,
capability attenuation, confinement, busy refusal, readonly policy, df and
persistent reopen. Host e2fsck/fsck.fat and direct payload reads verify results.
`test-boot-fsck[-uefi]` additionally starts with unclean ext2 and FAT32 volumes and exercises the embedded checkers. `test-root-recovery[-uefi]` checks dirty-root repair and persistence. It also verifies that pass-zero and mismatched-root refusals preserve both disks.
All fixtures operate on regular temporary files and never format host disks.

The 2026-11-14 Ryzen/KVM qualification passed Intel and AMD IOMMU fixtures,
BIOS/UEFI mounts, LTO/non-LTO builds, host sanitizers, required MWAITX and
AUTO/masked service execution, and ext2-root BIOS/UEFI reboot/shutdown/button
regressions. Read-only ext2/FAT32 lifetime fixtures also passed with unchanged
host disk hashes. The shared-page test injects both a refused fence and a refused
owner release, verifying retry without poisoning and catalog withdrawal before
raw ownership resumes.
