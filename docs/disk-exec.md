# Executables from ext2

See [writable filesystems](writable-filesystems.md) for mount policy, privileged
execution and durability. The image ownership below applies to both read-only
and writable ext2 mounts.

Static ELF64, static PIE, and native dynamic programs can execute from explicitly
mounted ext2. Normal boot still uses the embedded root and authenticated
init; the raw BIOS/EFI boot layouts are unchanged. Disk programs acquire no
service role. Setuid/setgid transitions now require explicit non-nosuid mounts and the
secure execution policy described in the writable-filesystem contract.

## Image ownership

`vfs::Image` holds immutable bytes. Embedded images retain their exact permanent
addresses, preserving compiled image identity and avoiding copies. Ext2 executable
sources retain a reference-counted inode image lease, owning `Path` and resource
ticket; they read canonical pages on demand. O_IMAGE_SOURCE descriptors retain
the same lazy lease; legacy O_IMAGE descriptors retain full-file copied snapshots.
The path retains the inode and mount, including after namespace detach. Read-only
mounts pin a frozen cache/media epoch; writable mounts use an inode image lease that excludes conflicting writes and authorization changes.
Copied snapshot construction publishes nothing until every byte is copied. Lazy
source admission publishes only after acquiring the immutable inode lease; errors
leave the caller's output intact. Image::data() may be null for a nonempty source;
loaders use bounded Image::read calls.

The main ELF and interpreter require directory search plus execute permission,
including ext2 access ACLs. They do not require read permission: execute-only
files work. Authorization metadata is captured under the source image lease.
The explicit `Filesystem::image_read` contract returns zero for a full read or a
negative errno. It requires stable bytes and authorization while the image lease
is held. Ordinary file reads alone cannot opt a backend into execution.
Writable ext2 supplies execution/write exclusion and coherent authorization
through its image-begin/end callbacks.

Each lazy VM backing retains its Image, shared across region splits and COW
fork. Faults prepare immutable bytes outside VM locks, then revalidate mapping
identity before installation. Ext2 source reads may perform filesystem I/O;
complete canonical pages share cache frames across independent address spaces,
while writable data uses private COW and partial pages preserve zero padding.
Embedded and copied snapshots need no backend read. Failed
loads, unmap and process retirement release these references. Last release only
queues retirement; a boot-long ordinary kernel thread drops the source path,
media lease, buffer and accounting outside VM locks. Pending retirement remains
charged. No filesystem or cache teardown runs in hard IRQ/deferred callbacks.

Image source sizes are bounded to 16 MiB each, 64 objects/64 MiB globally, and 16
objects/32 MiB per effective UID. They also consume the user task backing-byte
budget. Lazy sources conservatively retain the same logical-byte charge without
allocating a full-file buffer. Leased sources of the same inode/UID/attachment/nosuid policy coalesce after reauthorization;
fork shares the existing charge. Copied snapshots remain independently charged. Oversize files return EFBIG, image
quota exhaustion EAGAIN, allocation failure ENOMEM and interrupted copying EINTR.
Empty/malformed executable images return ENOEXEC; interpreter lookup preserves
its underlying error. Internal loader allocation failures not distinguished by
the existing ELF parser may still return ENOEXEC. No process/credential/descriptor
commit occurs before image and stack preparation succeed.

## Native dynamic dependencies

`O_TUNIX_IMAGE` (`TU_O_IMAGE`) is a native, read-only open extension for loader
snapshots, not a POSIX flag. It requires ordinary read permission and an admitted
image backend, without requiring an execute bit on a DSO. It rejects write,
create, truncate, append and directory combinations. The resulting descriptor
has normal rights, dup/fork shared offsets, seek/stat and CLOEXEC behavior; the
flag is an open request, not a persistent F_GETFL status bit. Ext2 snapshots
retain their source until the last descriptor reference is retired. FAT32 and
other unqualified backends reject the request with EACCES.

The interpreter and runtime loader use `O_TUNIX_IMAGE_SOURCE` (`TU_O_IMAGE_SOURCE`)
with the same read/namespace/noexec admission, opting into an immutable source
lease instead of a full-file copy. Closing the descriptor leaves its metadata
view and segment mappings valid. Writes and authorization changes to the leased
inode are refused until the final mapped/source owner retires. Concurrent opens
reauthorize independently and coalesce retained source charges only for the same
inode/UID/attachment/nosuid policy.

Read-only metadata views and atomic `TU_IMAGE_MAP` reservations avoid whole-file
and segment copies. Complete clean pages share canonical backing, writable
segments use private COW, and partial pages/BSS preserve zero-fill semantics.
The [runtime loader](runtime-loader.md) documents path search, module limits,
TLS/IFUNC, CET SHSTK, RELRO, W^X and quiescent unloading. Disk files do not acquire
authenticated service authority.

## Validation

```sh
make -j4 test-disk-exec IOMMU_TEST_VENDOR=amd
make -j4 test-disk-exec-uefi IOMMU_TEST_VENDOR=amd
make -j4 test-disk-exec IOMMU_TEST_VENDOR=intel
make -j4 test-disk-exec-uefi IOMMU_TEST_VENDOR=intel
```

Run VMs sequentially. These targets build `DISK_EXEC_TEST=1 EXT2_TEST=1` in
`build/disk-exec`, with kernel AHCI and a disposable standard-tool ext2 image.
`disk-static.elf`, `disk-dynamic.elf` and `libdisk.so` are deliberately absent
from USER_ELFS and the embedded root. The fixture mounts ext2 at `/mnt` and a
second read-only alias at `/lib`; it supplies both the disk interpreter and the
existing library names needed by ordinary embedded regression programs.

The kernel test exercises partial-copy failure, size/quota refusal, retained
lazy backing across split/fork/unmap/detach, final media reuse and accounting
reclamation. Userspace tests cover disk static/dynamic execution, DSO constructors,
main/module TLS, pthreads, COW, execute-only files, ACL admission/refusal,
non-elevating set-ID bits, inherited/CLOEXEC descriptors and failed-exec rollback.
The runner also requires NIC, keyboard and SCI progress and unchanged whole-disk
hashes. Existing ext2/FAT32, host/GPR, userspace, Bash/UEFI and MWAITX/AUTO/masked
service tests remain regression gates. Evidence stays under BUILD_DIR; emulator
results are functional qualification, not physical or performance measurements.
