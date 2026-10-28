# Disk filesystems and kernel storage

Approved direction: kernel-owned AHCI/block I/O, VFS, cache, FAT32 and ext2.
AHCI/SATA precedes NVMe. ext2 is the native root; FAT32 serves interchange and
EFI volumes. Include privileged setuid/setgid execution, not merely stored bits.
This document records implementation gates across sessions. A gate is complete
only with its stated validation; helpers alone do not qualify live hardware.

## Implementation order

1. Kernel block requests and AHCI: bounded asynchronous queues, scatter/gather,
   DMA lifetime, interrupt completion, cancellation, errors and durable flush.
   Reviewed Q35 acquisition, whole-group ownership, IOMMU enrollment before
   interrupt setup and explicit kernel-device fault containment are prerequisites.
   Ordinary SATA DMA commands first; NCQ and NVMe later.
2. Mutable VFS: owning inode/dentry/mount/path/cwd references, directory and inode
   mutation locking, open-unlink lifetime, namespace invalidation, unified file
   data cache, metadata buffers, bounded reclaim and writeback reserves. Expand
   pathname/dirent limits, with a deliberate native ABI update. Symlink traversal
   must preserve capability-mode confinement beneath delegated directories.
3. GPT/MBR partition views and read-only FAT32/ext2. Check every on-disk extent
   and feature. FAT: short/long names, Unicode/case policy, active/mirrored FATs,
   chain-loop checks. ext2: 1/2/4-KiB blocks, direct/indirect maps, sparse files,
   directories, hard links and short/block symlinks. Enforce modes/ACLs already
   on read-only mounts. Reject unsupported incompatible features; refuse unsafe
   writable mounting, including conflicting raw access and alias mounts.
4. Disk executables: replace permanent image pointers with owning immutable
   snapshots, coherent metadata authorization and execution/write exclusion.
   Main ELF, interpreter and DSO reads must have stable backing. Preserve CET,
   W^X, TLS and failed-exec rollback. First milestone: execute a binary absent
   from the kernel, then a disk dynamic executable and DSO. Keep embedded init,
   recovery and signed service roles; ordinary disk/setuid exec grants no role.
5. Writable ext2: allocation, sparse writes, truncate, create/unlink/rename,
   hard/symbolic links, atomic append, positioned I/O, chmod/chown/timestamps,
   descriptor rights and directory synchronization. Central VFS permission checks
   cover search, parent mutation, sticky directories, supplementary groups,
   umask and setgid-directory inheritance. Existing FDs retain admitted access.
6. Linux-compatible POSIX-style access/default ACLs: named users/groups, mask,
   chmod correspondence, default inheritance versus umask, strict validation and
   fail-closed reads. Use ext2's native xattr/ACL disk encoding and shared-block
   copy-on-write. Add libc ACL interfaces and getfacl/setfacl tools. This is the
   POSIX.1e draft ACL model, not NFSv4 or a finalized POSIX.1 ACL standard.
7. Privileged exec: prepare credentials and image together, commit together;
   effective/saved IDs change while real IDs and supplementary groups survive.
   Add nosuid/no_new_privs, AT_SECURE, secure_getenv and secure interpreter/DSO
   resolution. Include write/chown bit clearing, writable-open races, signal
   permissions and standard descriptors. No set-ID script elevation; no escape
   from capability mode. Qualify static then dynamic privileged executables.
8. Writable FAT32 and durability: chain allocation/free, growth/truncate,
   mutation/rename, aliases/LFN, FAT mirrors and FSInfo, open-file identity.
   Ownership/modes are mount policy, not persistent UNIX metadata; unsupported
   ACL/chown changes must not pretend success. Default interchange mounts use
   nosuid,nodev,noexec. Implement fsync/fdatasync, clean unmount, device flush,
   writeback errors and bounded background work. No journal: runtime rename
   atomicity does not imply power-loss atomicity. Dirty/uncertain disks need
   explicit read-only/refusal policy and offline repair.
9. Disk root and tooling: separate data image first; keep current boot images.
   Mount ext2 root/devfs and retain embedded recovery. No host mounts/loop devices
   or host-disk writes. Build/populate with explicit mkfs features; ordinary
   rebuilds preserve writable images. Reset is explicit; tests use throwaway
   copies. Later work: demand-paged file mmap, NVMe, journaling, disk-backed
   authenticated services and physical platform qualification.

## Validation gates

Compile production helpers under sanitizers and kernel GPR flags. Exercise
malformed images, overflow, allocation/I/O failures and persistent write errors.
Round-trip Linux tools, e2fsck/fsck.fat, ownership and ACLs. Test concurrent
lookup/rename/unlink, offsets/append/truncate, exec races and busy unmount.
Test privilege and capability bypass attempts, flush/reboot persistence and
injected interrupted writes. Run AMD-Vi/VT-d BIOS/OVMF profiles sequentially,
production/debug, plus existing service and MWAITX/AUTO/fallback regressions.
QEMU success is functional evidence, not physical or performance qualification.

## Step 1 checkpoint

The bounded kernel block/AHCI implementation is complete for the reviewed virtual
provider. See [the storage contract](storage.md) for API ownership, DMA lifetime,
fault attribution, test commands and limits. `AHCI_BOOT=1` is explicit; ordinary
boot retains its current disks. The driver owns only an additional isolated Q35
controller, never the chipset/boot controller. FAT32/ext2 and mutable VFS work
have not started.

Implemented: checked block geometry/lifecycle/FIFO, immutable device registry,
owned request buffers, per-port workers, shared remapped INTx, isolated DMA,
IDENTIFY/LBA48/PRDT, read/write/flush, cancellation and permanently retained
uncertain requests. Whole-group claims and unit fault intake are shared with
userspace device services. No automatic reset/retry, NCQ, hotplug or physical
provider is implemented. Four-KiB logical sectors have codec coverage only;
live QEMU disks use 512-byte logical sectors.

Validation evidence is retained under `build/ahci/`: `final-matrix.json`,
`production.json`, `storage-only.json`, `regressions.json`, individual logs and
runner evidence.
The full host suite/GPR audit is in `build/ahci-host.log`. These paths are local
generated artifacts, not tracked qualification data. Consult their result codes
when resuming; do not infer success from a partially populated manifest.

Validated on 2026-10-28 with host KVM: 28 mixed AHCI/NIC cases plus 12
storage-only cases across AMD-Vi/VT-d and BIOS/OVMF; four production and four
debug boots; existing NIC and unit-overflow regressions on both vendors/firmware;
required MWAITX, AUTO and masked-fallback service execution. Required MWAITX
recorded real hardware attempts with zero PAUSE fallback. The full host suite,
focused final storage tests and GPR audits passed. No physical or performance
qualification is claimed.

Next is Step 2: mutable VFS ownership, namespace locking and cache foundations.
Keep filesystem authority, exec image backing and disk durability gates from the
plan above; storage transport success alone does not satisfy them.

Protocol references:
- [Intel AHCI 1.3.1](https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/serial-ata-ahci-spec-rev1-3-1.pdf)
- [ATA identify field definitions](https://github.com/torvalds/linux/blob/master/include/linux/ata.h)
