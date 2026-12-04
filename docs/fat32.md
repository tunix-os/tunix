# FAT32

The kernel FAT32 backend reads files and directories from a stable partition view through the shared cache. This page covers format admission, filename lookup and the read-only fixture, which mounts a disposable volume at `/mnt`. For mutation, synthetic permissions and clean shutdown, see [writable filesystems](writable-filesystems.md). For mounting by device, label or UUID, see [mount administration](mount-filesystems.md).

## Reader and format policy

`kernel/fs/fat32.cpp` is an allocation-free reader over `partition::Reader`.
`open` checks geometry and the root chain before publishing immutable state.
Callers own the stable backing and independent cursors. Lookup checks the entire
directory for ambiguous long/short aliases and validates the selected chain
before returning it. A caller using `read` directly must first validate its Entry;
ReadCursor is a trusted per-volume hint, never imported from media/userspace.

| On-disk field | Reader admission rule |
| --- | --- |
| Sector and cluster size | Logical sectors are powers of two from 512 through 4096 bytes and must match the reader. Clusters are powers of two through 32 KiB. All extents must fit both partition and volume. |
| FAT copies | Accept one or two. Respect the active FAT and compare mirrored entries as each chain is traversed. |
| Boot parameters and FSInfo | Check agreement with a present backup BPB. Check the advertised FSInfo location and ignore its allocation hints. |
| State and chains | Refuse dirty/hard-error state, free/bad/reserved links, truncated or cyclic chains, and unsupported version or reserved fields. |

This is not an fsck implementation: it does not scan every allocated cluster or
detect all cross-linked files and lost allocation. It validates visited chains
and namespace records. Read-only admission still requires a clean volume. The
[stable-media contract](storage.md#partition-discovery-and-read-only-views)
excludes Tunix raw mutation through the last filesystem reference; it cannot
prevent an external host process from modifying an attached image.

The 32-bit file-size field permits files up to 4 GiB minus one byte. Chain
validation derives its bound from that size, the cluster size and the actual
volume. A directory has up to 65,536 physical slots including long-name slots.
Short-name generation scans the occupied aliases and long names once. Its
candidate range follows the directory's allocated slots. Longer UTF-8 names
fail with ENAMETOOLONG at the 255-byte pathname-component limit.
The original read-only fixture used 512-byte sectors. The [dosfstools qualification](userland-waves.md) also exercises formatted volumes on 4-KiB logical-sector namespaces.

The format reference is Microsoft's [FAT32 File System Specification 1.03](https://www.isdaman.com/alsos/protocols/fats/fatgen103.pdf).
See also [Linux's chain traversal](https://github.com/torvalds/linux/blob/v6.12/fs/fat/cache.c)
and [directory slot limit](https://github.com/torvalds/linux/blob/v6.12/include/uapi/linux/msdos_fs.h).

## Names and synthetic metadata

| Directory entry | Lookup and enumeration |
| --- | --- |
| Long name | Preserve UTF-8. Fold ASCII letters and match non-ASCII bytes exactly. No normalization or full Unicode case folding. |
| Short alias | Decode CP437 and honor NT lowercase flags. The alias and long name resolve to the same inode. Readdir prefers the long name. |
| Malformed long-name sequence | Validate sequence, checksum, padding and UTF-16 surrogate pairs. Return an error even if a short alias follows. |
| Volume label, dot or ancestor | Skip volume labels. VFS supplies `.` and `..` from pinned ancestry. Refuse ancestor directory-cluster cycles on lookup. |

All objects are owned by uid/gid 0. Directories use mode 0555; regular files use
0444, regardless of the FAT read-only attribute. These are synthetic mount
policy, not persistent UNIX permission bits. No special nodes, symlinks, set-ID
metadata or ACLs are interpreted. Write opens return EROFS and executable access
is denied. Disk executable admission deliberately excludes FAT32. Writable mounts preserve
this noexec/nosuid/nodev policy.

## Read-only view ownership and concurrency

`fat32::Filesystem` opens a slice, builds the root and publishes it through
`vfs::MountBinding`. Its owner externally serializes open/attach/reset. A mount
interns inodes by physical short-entry offset (root uses a separate identity),
so simultaneous alias lookups share Node identity. The cache has 64 buckets and
at most 1024 retained inodes including root. It has no eviction yet: admitting a
new inode past that bound returns ENOSPC.

Existing cached inodes remain usable.
Directory enumeration streams disk records and does not intern every entry.
Dentries are not cached; consequently FAT directories cannot host nested mounts
yet. MountBinding refuses such cover edges with EBUSY. Supporting them requires
stable dentry identity so later lookup finds the published mount. The FAT root
can still be mounted over an embedded/managed directory such as `/mnt`.

Dentries own inode/parent references; inodes own the mount; the mount owns the
read-only partition view. Reset detaches the mount, closes new inode publication,
and drops cache references outside the index mutex. Files already open remain
readable and keep raw-write exclusion until final reclamation. This is a trusted
kernel teardown API, not userspace busy-unmount policy. Names and file metadata
remain immutable for the admitted media epoch.

Regular reads use bounded 64-KiB transient buffers, with a 4-KiB stack fallback
under allocation pressure. Contiguous clusters become bounded backend runs.
Inode-scoped chain hints are copied/published under the metadata mutex while the
filesystem I/O guard excludes mutation; inode publication invalidates them. The
pure reader also supports caller-owned cluster hints, which must be invalidated
after chain changes. Directory
enumeration keeps a per-open disk cursor and 512-byte record buffer.

Backward
seeks or a failed-copy cookie mismatch restart traversal. Dup/fork share these
cursors and the open-file offset. VFS reserves the offset, releases its short
mutex before backend I/O and user copyout, then commits transferred bytes.
Contenders wait interruptibly; every successful reservation must be released.
Directory callbacks inherit the topology read lease and return a copied record;
the common layer releases the lease before copying it to userspace.

## Validation

Install `dosfstools mtools` in addition to the existing build dependencies.
All fixture paths are ordinary files under BUILD_DIR; no mounts, loop devices or
host-disk writes are needed. Run VMs sequentially:

```sh
make -j8 test test-fat32 check-gpr
make -j8 test-fat32-io IOMMU_TEST_VENDOR=amd
make -j8 test-fat32-io-uefi IOMMU_TEST_VENDOR=amd
make -j8 test-fat32-io IOMMU_TEST_VENDOR=intel
make -j8 test-fat32-io-uefi IOMMU_TEST_VENDOR=intel
```

`test-fat32` is explicit rather than part of `make test`, because it requires
external formatting tools. It compiles the production reader under ASan/UBSan
and kernel flags. `tools/fat32_fixture.py` uses mkfs.fat/mtools, deliberately
fragments a file, verifies its contents independently with mtype, and runs
fsck.fat read-only. Cases include nested/empty files, CP437 and UTF-16 names,
long directories, active/mirrored FATs, geometry corruption, invalid chains,
ambiguous names, malformed LFN/surrogates, dirty media and read failures.

The live targets build a separate `FAT32_TEST=1 AHCI_BOOT=1 AHCI_TEST=1` image
with SELF_TESTS=0, SCHED_DEBUG=0 and BASH=0. Two KVM CPUs exercise real disk DMA,
VFS alias identity, open-file survival through detach, last-reference media
release, failed-copy offset rollback, fragmented seek/read, directory rewind,
write/execute refusal, and concurrent reads through duplicated descriptors.
The runner also requires NIC, keyboard and SCI progress and unchanged whole-disk
hashes after abrupt VM termination. Retain command/readback/serial/hash evidence
under `build/fat32/results`, plus the checkpoint logs/return codes under
`build/fat32/checkpoint`. These are functional virtual-provider tests, not physical
storage qualification or performance measurements.

Validated on 2026-10-28: the full host suite/GPR audit; all four production
AMD-Vi/VT-d BIOS/OVMF FAT32 profiles; an AMD-Vi debug FAT32 boot; four-CPU
userspace, UEFI/framebuffer keyboard and Bash regressions; ordinary AHCI
write/flush and partition I/O; and required MWAITX/AUTO/masked service execution.
Required MWAITX recorded actual worker/dispatcher hardware attempts with zero
PAUSE fallback. Affinity reports are retained per service profile. The final
`review.json` matrix covers the nested-mount rejection and reserved-entry checks;
`full-host.log`, `regressions.json` and `final.json` retain the other checks.

### Native FAT utilities

`mkfs.fat`, `fsck.fat` and `fatlabel` are supplied by dosfstools. For a
disposable, unmounted partition, `mkfs.fat -F 32 -s 1 -n TUNIXESP
tunix:disk1p2` creates a FAT32 volume with one logical sector per cluster.
Size the volume for at least 65,525 data clusters. A 300-MiB partition works
with both 512-byte and 4-KiB logical sectors. Use `fsck.fat -n tunix:disk1p2`
for inspection. Formatting, repair and relabeling request a partition writer
through storage-srv. Regular file operands use normal VFS permissions.
