# Scoped storage authority {#storage_capabilities}

Storage administration separates passive inventory, bounded layout probing, raw
content IO, partition-table editing and mount-namespace authority. Device/slot
names and observation IDs never grant access. The native
`tunix_storage_control()` API uses existing FD rights, transfer and lifetime
machinery; it does not introduce a second capability registry.

## Grants and descriptors

A root, unconfined ordinary process or init can mint a grant for a registered
boot-long device. Signed services need explicit delegation even when UID 0.
Each immutable grant contains operation rights, an exact device/selected source,
a sector extent and editable partition-slot mask. Derivation can only narrow
these. Outer FD attenuation also survives derivation and SCM_RIGHTS. Returned
handles are mandatory CLOEXEC. Namespace-scoped mount authority remains separate.

A probe returns an immutable geometry/partition snapshot. The catalog determines
the number of rows and the snapshot's metadata charge. The broker reads rows in
batches when it needs a numbered partition's extent. Existing hardware
queries remain passive and do not acquire media ownership. Probe data is bounded
metadata, not arbitrary partition contents. Raw data descriptors use direct
kernel VFS/cache/block operations, with no service RPC for each read or write.

They support relative read/write, positional IO, seek, stat and native geometry.
Writable descriptors retain existing nonoverlapping backing admission; mounted
or retained overlapping filesystem backing refuses a writer. Explicit sync uses
the existing cache/backend flush path. Raw writes copy a bounded chunk from
userspace before reserving physical-cache publication credit. Under pressure
the writer advances bounded writeback before dirtying more pages. Read-only probes/readers can share a live
canonical epoch; no media admission lock survives a userspace copy.

Raw-write authority cannot overwrite partition-table regions or boot code.
A whole-disk writer derives both fences from the validated GPT array sizes and
locations. A partition writer is confined to its already validated extent.
A data FD is neither a device/MMIO grant nor a file-backed mmap source. Closing
its last reference retires the backing owner; uncertain cleanup follows the
existing retained-owner containment policy.

## Layout planning and commit

An edit FD contains a private captured table and proposed bytes. Planning retains
no whole-medium exclusive owner, so interactive tools can keep a proposal open
while filesystems remain usable. Only captured canonical metadata windows are
accessible; partition contents are outside the edit descriptor. Staging does not
promise persistence: fsync returns ENOTSUP until a successful explicit COMMIT.

| Commit phase | Guarantee to the editor |
| --- | --- |
| Validate the proposal | Check bounds and overlap, redundant GPT copies and CRCs, preserved slots, extent ceilings and metadata rights. No grant permits boot-code writes. |
| Acquire exclusive admission | Recheck the captured bytes and layout revision. `EBUSY` before publication has no disk effects, so the caller can retry explicitly. |
| Publish and flush | Consume the session as soon as publication could have effects. Success flushes the admitted metadata. Failure may be partial. Never replay automatically or assume crash atomicity. |

The v1 editable profile is four primary MBR slots or canonical GPT 1.0 with
128 entries at LBA2 and the trailing reserved array. Sector sizes are 512/4096.
The table-byte view has the same layout constraints. Numbered partition opens
and typed probes support larger GPT arrays through ordinary partition discovery.
Extended and hybrid MBR tables are outside the supported format.

Layout generations never wrap. Whole-device grants retain their exact physical
extent authority across layout edits. Partition grants and open partition readers
reject stale revisions; they never follow a reused slot. Mount capabilities also
capture the revision during probing, and final mount/backing admission shares a
per-device administrative gate with layout commit. Mounted filesystem IO does not
take that gate. Immutable snapshots remain readable after a later layout change.

## Qualification

`test-storage-layout` checks attenuation and the pure validator against independent
512-byte/4-KiB MBR/GPT fixtures under sanitizers. `test-storage-tools[-uefi]`
exercises production syscalls against a disposable mounted root and scratch disk,
including planning without exclusivity, bounded data IO, busy admission, stale
references and confined descriptor transfer. Host inspection checks persisted
metadata and partition-relative bytes. No test opens a host block device.
`test-mount-fs[-uefi]` also checks 130 rows on a 256-slot GPT, scoped I/O on
slot 130 and write refusal inside both table arrays.

The broker and utility adapter are covered by the live fixture separately from
the pure layout validator. Physical N100 testing remains deferred.

## Broker and upstream utilities

`/sbin/storage-srv` is signed role 10, running as the dedicated storage account
(UID/GID 8). Init enrolls explicit kernel grants before publishing readiness.
The registry grows with admitted disks under descriptor and memory limits.
Once ready, workers share the immutable registry and look up device IDs in
sorted order. The NVMe storage-tools fixture uses 18 namespaces and probes
the last one through the broker.
Live conversations allocate stable records as clients connect. Disconnect
cancels queued work. An executing worker retains its request and requester proof
until it finishes. Workers dequeue jobs in publication order. Descriptor
admission and memory bound the number of clients,
while worker concurrency remains a separate policy. The storage-tools fixture
keeps 64 live conversations and exchanges two requests on each.
The broker has no ambient device, mount, MMIO, DMA or process-launch authority.
Clients inherit a discovery directory through `TUNIX_STORAGE_FD`; this permits
connecting, not opening a disk without authorization.

For a storage administration request, the kernel makes a leaf descriptor containing the accepted
caller's stamped principal and the broker's exact process/image incarnation.
It holds values, not an endpoint reference. The broker transfers this proof over
its init-delegated, process-bound user-srv connection. The account service checks
both identities, verifies a nonroot administrator's own password and current
account policy, and returns a conversation-bound decision. Ordinary root clients
cannot impersonate this broker protocol. Root callers use their existing account
administration authority. Passwords never appear in argv, environment or logs;
request buffers are wiped after use. Proofs and replies alone grant no authority.

The optional root-owned `/etc/storage-srv.conf` sets a positive decimal worker
count through `workers` (default 2), along with `root_rights` and `admin_rights`
(both default 47: all operations except
further grant derivation). Duplicate/unknown keys and invalid masks fail startup.
The loader sizes storage from the checked file length.
The kernel's enrolled grants remain an independent ceiling.

Changes take effect
after restart; they do not revoke descriptors already issued. Workers are
scheduler-managed and subject to ordinary thread and memory admission. They
perform control requests only. Issued data descriptors use
the kernel directly, without per-IO broker calls. On account-provider replacement,
init restarts the broker with a fresh delegated dependency; old discovery
connections cannot silently authorize through an unrelated incarnation.

### Interactive removable media

An ordinary user can request one operation on a ready USB partition from
the [TVVT dashboard](tvvt-shell.md#desktop-services) or a compatible
[D-Bus client](desktop-bus.md#storage-objects-and-permissions). This path is
independent of the raw administration masks.

| `removable` in `/etc/storage-srv.conf` | New mounts | Unmount |
| --- | --- | --- |
| `0` | Disabled | An existing personal attachment |
| `1` | Read-only | An existing personal attachment |
| `2` (default) | Read-only or explicitly writable | An existing personal attachment |

1. The bridge uses the bus-authenticated UID to find a desktop agent. The
   panel forwards a request through its private compositor connection.
2. The compositor asks `storage-srv` for a one-use ticket. The kernel checks
   the accepted peer, active physical seat, login, process image, mount
   namespace, broker incarnation and partition lifetime.
3. The compositor formats its own prompt from the device record. **Alt+Y**
   approves after presentation. **Escape** dismisses it. A worker handles
   broker and filesystem calls without blocking the display loop.
4. `TU_MOUNT_MEDIA` consumes the ticket. The kernel derives the source and
   filesystem type, revalidates the seat, broker and current volume and uses
   `/run/media/<uid>/<device-id>` under the login's private directory.

Mounts always carry `nodev,nosuid,noexec` and default to `ro`. A symlink
cannot redirect the leaf. Unmount requires the exact personal attachment and
uses normal busy checks and writeback. The ticket supplies neither raw device
access nor general mount authority. Cancellation after submission cannot
roll back a completed operation. Check the mount list before retrying.

### Selecting a disk or partition

Partition-content tools such as `fsck.ext4` accept the following broker
selectors. Use an explicit `tunix:` prefix when passing a device to a ported
utility. [Mount administration](mount-filesystems.md) also accepts the
conventional fstab forms.

| Selector | Identity |
| --- | --- |
| `tunix:disk1p2` | Partition 2 of disk 1 in the current inventory |
| `tunix:<uuid>` or `tunix:UUID=<uuid>` | Filesystem UUID for ext4 or ext2, or a FAT serial in `XXXX-XXXX` form |
| `tunix:LABEL=DATA` | Filesystem label, up to 16 bytes in the broker request |
| `tunix:PARTUUID=<id>` | GPT partition UUID in display order or an MBR signature and partition number in `XXXXXXXX-XX` form |

The broker authenticates the caller before searching enrolled whole-disk
grants. It narrows each candidate under the device layout gate. Duplicates
return `EEXIST`. A unique match still requires an authorized operation,
a current layout generation and a compatible lease. Formatting and repair
require an unmounted volume. Partition identities cannot authorize a
whole-disk partition-table edit.

The util-linux adaptation accepts explicit `tunix:disk0` names, matching native
inventory indices. `fdisk -l` obtains a PROBE-only immutable table-byte view;
writable fdisk/sfdisk/cfdisk obtain a private edit descriptor. The adapter's
internal staging barrier is distinct from public fsync. The final label writer
commits once through the kernel, which rechecks live ownership and revisions and
flushes the admitted update. Regular image paths retain upstream file behavior.

For example, on an explicitly selected, disposable, unmounted disk:

```sh
fdisk -l tunix:disk1
printf 'label: gpt\n,8M,L\n' | sfdisk --wipe never --wipe-partitions never tunix:disk1
cfdisk tunix:disk1
blkid -p tunix:disk1p1
```

`blkid -p` requires explicit content-read authorization; its partition-relative
raw reader does not gain writable table rights. An ordinary image-file path
requires only its ordinary VFS permissions. [Device nodes](device-management.md)
such as `/dev/diskN` describe hardware. They provide neither raw bytes nor
Linux block-control ioctls. A nonroot native tool prompts on
`/dev/tty`, preserving piped scripts on stdin and restoring echo on cancellation.
The table-only descriptors cannot inspect or erase filesystem signatures;
request `--wipe never --wipe-partitions never` when scripting native edits.
Explicit wipe requests fail rather than pretending to erase data. Whole-device
layout changes remain refused while overlapping mounts or writable owners exist.

The live fixture also checks administrator password success/failure, forced
broker replacement, account-provider replacement, issued-FD survival, stale mount
grants and outer-FD attenuation. Table views mask incidental MBR reservation
contents; turning a private MBR proposal into a protective MBR does not reveal
those captured bytes. MBR-only edits cannot zero that data using layout rights.

Qualified VM coverage includes BIOS and UEFI, AHCI and NVMe, Intel and AMD
IOMMU fixtures, and a full-LTO NVMe/UEFI build. The fixtures use two vCPUs and
scheduler-managed service workers. They are functional coverage, not storage
throughput measurements or physical-device qualification. The host validator
uses independent MBR/GPT fixtures and sanitizers; signing verification includes
both the account and storage roles. Doxygen builds the API and guides together.
