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
   pathname/dirent limits, with a deliberate native ABI update. Reject symlinks
   until confined traversal is integrated with Step 3's disk backends.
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
controller, never the chipset/boot controller. The later checkpoints below record VFS and filesystem progress.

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

## Step 2 checkpoint

Complete for the bounded kernel interfaces. This implements owning inode/dentry/mount/path/cwd
references through actual lookup/open/fork/exec/exit paths; a bounded shared cache
with hashed identity, page locks, dirty versions, metadata-slot reserve and sticky
writeback errors; and a real AHCI metadata-cache adapter. The native directory
record/path limits are deliberately updated together. Managed namespaces now
have per-directory/inode locks, rename serialization, link/unlink lifetime,
revision validation and copied enumeration records. Kernel mount publication
preserves detached paths and rejects topology/ownership cycles. Two reserved
AHCI slots with preallocated page buffers permit cache I/O despite ordinary
request-slot exhaustion and denied staging allocation. See
[VFS foundations](vfs-foundations.md) for ownership, bounds and validation.

Normal boot still uses immutable embedded root/devfs. The manager holds complete
directories (4096 children maximum), and its APIs are trusted kernel operations,
not disk metadata transactions or userspace mutation authority. Step 3 must
integrate disk inode identities and confined symlink traversal; unsupported node
types remain rejected meanwhile. Public mutation/permission operations,
writeback policy and ordinary busy-unmount admission belong to later stages.
No disk filesystem, partition parser or disk executable support is claimed here.

Validated on 2026-10-28: full host suite/GPR audit, userspace lifecycle/path tests,
UEFI and framebuffer keyboard tests, Bash, four AMD-Vi/VT-d BIOS/UEFI AHCI cache
profiles, and required MWAITX/AUTO/masked service execution all passed. Local
results for the namespace/reserve checkpoint are retained in
`build/namespace-results/results.json` and its logs; `userspace-final.log` covers
the additional detached-cover cycle regression. The earlier ownership/cache
checkpoint remains in `build/vfs-results`. Next is Step 3's partition views and
read-only filesystem integration.

Protocol references:
- [Intel AHCI 1.3.1](https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/serial-ata-ahci-spec-rev1-3-1.pdf)
- [ATA identify field definitions](https://github.com/torvalds/linux/blob/master/include/linux/ata.h)

## Step 3 checkpoint: partition discovery and views

In progress. Checked primary MBR/GPT discovery and owning read-only partition
views are implemented. All slices share the parent disk's cache identity; no
partition-relative duplicate cache is created. Parser publication is all-or-none,
and hybrid/extended MBRs, damaged GPT redundancy and unsupported extensions are
explicit refusals. Read [the partition contracts](storage.md#partition-discovery-and-read-only-views)
before integrating filesystems, especially enforced stable-media admission and
the current whole-device 4-KiB capacity requirement.

Host sanitizers and kernel GPR compilation, independently generated util-linux
tables, and real AHCI partition reads on AMD-Vi/VT-d with BIOS/OVMF passed. The
live runner requires unchanged disks, NIC and keyboard/SCI progress. The full host
suite and ordinary AHCI write/flush regression also passed. Local evidence is in
`build/partition/results.json`, per-profile logs/readbacks/hashes,
`build/partition/tools/interop.json` and `build/partition/final-host.log`.

The subsequent FAT32 checkpoint implements the first read-only filesystem.
Next within Step 3: ext2, confined symlinks and modes/ACL authorization. Disk
executables and persistent write APIs remain later gates.

### Enforced stable-media admission

Read-only views now enforce their own storage stability. The physical block
registry excludes write/flush submissions while a media read lease exists, and
keeps mutation charges until actual request release. Cache freeze serializes
against writeback, refuses pinned/dirty/failed state and invalidates clean stale
pages before the first view is published. All slices share that epoch; the final
owner releases admission. Raw AHCI submission is private to its registered backend.
Read-only aliases are supported; writable-mount/overlap claims remain a later gate.

Validation includes sanitizer host contention and request-lifetime tests, kernel
cache freeze/thaw tests, real AHCI stale-cache/dirty/pinned/last-slice cases and
uncertain-write refusal across the four vendor/firmware profiles. Evidence is in
`build/media-admission/results.json` and its logs, `build/media-userspace.log`,
and the AHCI/partition runners' retained hardware and image records. Inspect the
manifest before treating an interrupted matrix as complete.

## Step 3 checkpoint: read-only FAT32

Implemented: a checked allocation-free FAT32 reader and a kernel VFS backend over
stable partition views. Long names decode UTF-16 to UTF-8; matching folds ASCII
letters only, preserves exact non-ASCII characters, and uses fixed CP437 for short
names. This is the user-approved initial policy. Full Unicode case folding is
deferred. Short/long aliases share an interned inode. Directories, fragmented
regular files, seek and shared dup/fork offsets use the normal VFS interfaces.

Mounts currently synthesize root ownership, 0555 directories and 0444 files;
there are no FAT permissions/ACLs, device nodes or executable authority. Files
retain media exclusion through detach and final reclamation. Ordinary boot does
not discover/mount data volumes automatically. The explicit FAT32 fixture mounts
at `/mnt` and checks real userspace reads, concurrent duplicated descriptors,
failed copyout, rewind, alias identity and unchanged disks. Read [FAT32 contracts
and validation](fat32.md) for bounds, corruption policy and commands.

The following ext2 checkpoint completes read-only modes/ACL enforcement and
confined symlinks for the bounded initial profile. Disk executable snapshots are recorded in the Step 4 checkpoint below. No writable mount,
persistent metadata mutation, privileged disk exec or physical storage support is
claimed here. Local validation is retained under `build/fat32/checkpoint` and
`build/fat32/results`; inspect return codes before treating a matrix as complete.

Validated on 2026-10-28: host sanitizers/GPR audit, four production FAT32
vendor/firmware combinations, a debug FAT32 boot, userspace/UEFI/keyboard/Bash,
AHCI/partition regressions and required MWAITX/AUTO/masked services. Required
MWAITX used actual hardware with zero PAUSE fallback. See `docs/fat32.md` for
evidence paths and the deliberately unsupported nested-mount policy.

## Step 3 checkpoint: read-only ext2

Implemented for the bounded virtual-provider profile. `ext2::Volume` validates
plain ext2 geometry, allocation/metadata extents, inodes, directories and direct
through triple-indirect maps. The kernel VFS backend supplies sparse reads,
hard-link identity, imported uid/gid/mode/stat fields and short/block symlinks.
Cached POSIX-style access ACLs participate in all pathname/search/open/access/
chdir permission checks; malformed ACLs fail closed. Default ACLs are validated
now, with inheritance/mutation still deferred. The shared resolver reapplies
permissions and strict capability-directory confinement after each bounded link
expansion. Read [ext2 contracts](ext2.md) before changing formats or authority.

Normal boot remains embedded, with no automatic disk mount or execution. ext2
and FAT32 currently refuse nested mount covers because their dentries are not
interned. No writable namespace, ordinary unmount API or ACL-management syscalls
are introduced. Step 4 below adds owning immutable executable snapshots, stable
main/interpreter/DSO reads and execution/write exclusion.
Privileged set-ID execution remains Step 7 and grants no authenticated service role.

Local host/VM evidence is under `build/ext2/checkpoint` and `build/ext2/results`.
Completed matrices must have successful return codes; retain their serial,
commands, disk hashes and service affinity reports. No physical/performance
qualification is implied.

Validated on 2026-10-28: full host suite/GPR audit; 1/2/4-KiB blocks and
128/256-byte inode fixtures under sanitizers; four AMD-Vi/VT-d BIOS/UEFI
production profiles; an AMD-Vi debug boot; four-CPU userspace, FAT32, Bash and
UEFI/framebuffer keyboard regressions; required MWAITX/AUTO/masked services.
Required MWAITX recorded actual hardware attempts and zero PAUSE fallback.
Completed reports are `build/ext2/checkpoint/results.json`, `final.json` and
`debug.json`, with separate affinity reports and per-profile serial/hash evidence.


## Step 4 checkpoint

Owning `vfs::Image` snapshots now support static and dynamic ext2 executables,
interpreters and native DSO reads. Embedded signed images preserve exact identity;
disk copies acquire no service role or set-ID transition. Snapshot source paths
retain the frozen media epoch across detach, VM split and COW fork, with final
cleanup on an ordinary reclaimer thread. Full-file snapshots are bounded by
per-image, per-UID, global and task backing budgets. Main/interpreter execution
uses search/execute permissions and cached ACLs; native DSO snapshot opens use
read permission and explicit backend admission. FAT32 stays noexec.

See [disk execution](disk-exec.md) for lifetime/locking, limits and tests.
`test-disk-exec` and `-uefi` build disk-only static/dynamic programs, a disk
interpreter and DSO; the test-only `/lib` mount is explicit. Normal boot remains
embedded. The next implementation gate is writable ext2 (Step 5), followed by
ACL mutation/inheritance and privileged execution; current read-only contracts
must not be silently relaxed. Evidence is retained in
`build/disk-exec/checkpoint` and `build/disk-exec/results`; consult completed
return codes and serial markers rather than assuming every planned run passed.

Validated on 2026-10-28: all four AMD-Vi/VT-d BIOS/OVMF disk-exec profiles in
both production and SELF_TESTS=1/SCHED_DEBUG=1 builds; eight ext2/FAT32 regression
profiles; full host/GPR and standard-tool ext2 checks; four-vCPU userspace;
Bash and UEFI/keyboard; pinned two-vCPU required MWAITX, AUTO and masked fallback
services. Required MWAITX and AUTO recorded hardware-helper attempts with zero
PAUSE fallbacks; the masked run recorded no hardware attempts. Retained manifests
are `checkpoint/matrix.json`, `checkpoint/regressions.json` and
`checkpoint/final.json`. The final runner also hashes disk executable inputs and
checks that disk-only programs/DSO are absent from the raw BIOS boot image.


## Remaining implementation sequence (active)

Continue through Steps 5–9 without a new approval gate unless a critical problem
or a substantial unresolved design choice appears. First establish exclusive
writable media/cache epochs, then ext2 mutation and VFS syscalls, ACL mutation and
inheritance, secure privileged exec, writable FAT32/durability and explicit disk
root/population tooling. Preserve earlier read-only, execution and service tests
at each integration checkpoint. Writable admission conservatively owns the whole
physical medium initially, excluding even disjoint alias mounts and raw requests;
partition-range concurrent owners can follow after coherence is qualified.

## Steps 5–9 implementation checkpoint

Writable ext2, access/default ACL changes and inheritance, privileged static/dynamic
exec, writable FAT32, clean busy-unmount, bounded background writeback and explicit
ext2 disk-root tooling are implemented. Read [the current contract](writable-filesystems.md)
for limits, ownership and commands; the earlier checkpoints above describe their
then-read-only profiles. Default boot remains embedded; ROOT_DISK=1 opts in.

Validated on 2026-10-28: host sanitizers and standard tools; 1/2/4-KiB ext2
blocks and 128/256-byte inodes; native ACL/xattr COW; 512/4096-byte FAT sectors
with active/mirrored tables; 16 production and 12 debug AMD/Intel BIOS/OVMF cases.
Read-only FAT/ext2/disk-exec regressions, AHCI normal/partition/error/timeout/fault
profiles, explicit fork-inherited no_new_privs, namespace races and open/image
busy-unmount checks passed. Dirty-root refusal, offline repair and reboot
persistence passed on all four vendor/firmware profiles. Single-data-disk Bash
created a persistent file through real PS/2 input on all four profiles as well.

Four-vCPU userspace, Bash, UEFI/framebuffer keyboard, and pinned two-vCPU
MWAITX/AUTO/masked service regressions passed. Required MWAITX recorded 1652
worker and 219 dispatcher hardware attempts with zero PAUSE fallback; AUTO also
used hardware, while the masked profile recorded zero hardware attempts.
These are functional emulator results, not performance or physical qualification.

Evidence: build/filesystems-final/matrix.json, regressions.json, last-checks.json,
service affinity reports, build/filesystems-host-final.log and the per-fixture
serial/command/hash/fsck artifacts. Steps 5–9 have no remaining implementation
gate for this bounded profile. Future work remains demand-paged file mmap, NVMe,
journaling, disk-backed authenticated services, general mount/shutdown management
and physical platform qualification; none is silently enabled.
