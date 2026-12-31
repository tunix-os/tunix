# Kernel block I/O, AHCI, NVMe and USB

The kernel block layer connects AHCI, [NVMe](nvme.md) and
[USB Bulk-Only](usb.md#mass-storage) devices to [FAT32](fat32.md) and
[ext2](ext2.md) through explicit VFS mounts. Raw userspace IO is available only through explicit
[scoped storage descriptors](storage-capabilities.md); registry names are not
ambient device nodes. See [writable filesystems](writable-filesystems.md) for writable
mount admission, ACL changes, privileged execution, durability and disk root.

The native BLOCK observation query and `lsblk` list registered whole-device geometry
without issuing I/O or acquiring a raw descriptor. They remain usable while a
filesystem holds write ownership. Owner-published partition/filesystem/mount metadata is available for writable
views; scanned read-only views also publish shared partition catalogs. Unscanned
and unowned media remain explicitly unknown. See [hardware observation](hardware-observation.md).
Registry names are not /dev nodes.

## Admission and boot

`AHCI_BOOT=1` explicitly enables the reviewed virtual provider. It defaults to
zero and requires normal IOMMU activation and live ACPI. The test launcher adds
one independent QEMU `ich9-ahci` behind an isolated root port; the chipset's boot
controller stays firmware-owned and blocked after takeover. Interactive launchers add a data controller only with `ROOT_DISK=1`. No physical AHCI provider is qualified.

The Q35 handoff reserves BAR5 and configuration ownership before programming the
controller. The shared boot-long group registry admits only the complete singleton
group, with catalog/path/ACS and unit coverage checks. Kernel ownership does not
bypass userspace device isolation. The domain enrolls before interrupt remapping
initializes, which is required by AMD-Vi's requester table construction. The driver
resets only its separately owned controller, identifies ATA disks, and registers
immutable block devices after activation succeeds. Command failure contains the
issuing HBA. An IOMMU unit fault still contains its affected controllers. Initialization failure retains
claims/backing and stops the selected boot path.

Each admitted AHCI controller owns its IRQ subscription, DMA domain, ports and
request workers. Block tickets identify the registered port. The driver allocates ports from the
implemented-port bitmap and checks each register block against the mapped BAR
span. Firmware handoff accepts all 32 implemented ports and waits for a full
32-tag command bitmap to drain before stopping DMA. The Q35 handoff reads PI in the first page and extends the exclusive register
claim through the highest advertised port before inspecting its registers. Each populated port has
one scheduler-managed kernel worker and one active, non-NCQ command. Multiple
kernel threads, including other CPUs, can submit concurrently. Completion uses
ACPI `_PRT` routing and remapped shared INTx. The hard handler only acknowledges
status and signals sticky completions; it does not allocate, copy data or wait.

## Request and memory contracts

`kernel/include/kernel/block_device.hpp` defines the transport-independent
registry and submit/cancel/wait/release API. Fixed devices register at boot.
USB may append an attachment later. Disk identities are never reused, so
open volumes and cache state stay bound to their original medium across replug.
Each registered device owns a copied description with transport, optional PCI
location, transport unit (AHCI port, NVMe NSID or USB attachment sequence),
and bounded sanitized model/serial strings.

The additive BLOCK_DETAIL observation query and lsblk expose these fields without
changing existing query sizes or granting raw disk access. Attachment coordinates are
boot-local; model/serial strings neither prove uniqueness nor grant authority.
Callers own their handles and must not release a
handle concurrently with another operation on that handle. Requests validate
sector arithmetic, device bounds, transfer size and flush support before dispatch.

| Block operation | Caller contract |
| --- | --- |
| `submit_batch` | Admit up to 32 requests and return the exact accepted prefix. Failed and later output slots stay untouched. Every accepted handle needs release. Software admission does not imply a single hardware doorbell. |
| `poll` | Inspect one exact ticket without copying or waiting. A busy result means lock contention: retry the inspection. |
| `observe`, `wait_activity` | Capture the device generation before scanning its owned tickets. Wait with an absolute monotonic deadline only if all inspections succeeded and work is pending. Rescan after every wake. |
| `wait` | Collect completed read data. Uncertain tickets cannot be released until the backend proves retirement. |

The activity primitive watches one device. Backends lacking the asynchronous
hooks report unsupported; callers can still use synchronous block I/O.

The shared request ledger defaults to one active command, preserving AHCI's
behavior. An explicitly configured depth supports out-of-order completions while
publishing ordinary traffic in FIFO order by default. Explicit
[application I/O weights](workload-resources.md#block-io) permit reordering
within eligible reads or disjoint writes. Flush waits for all prior active
commands and blocks later publication until its completion. A backend using this
ledger across hardware queues must share one ledger or supply a namespace-wide
admission predicate.

Independent FIFOs alone cannot establish a cross-queue barrier.
Tickets keep stable slot numbers across backlog growth. FIFO dispatch, queued
cancellation and slot recycling take constant time. A full serial-transport backlog
doubles its metadata storage under the owning mutex before admitting more work.
NVMe uses queue-local ledgers plus the shared `block::Order` epoch policy; AHCI
retains one ledger per port. No userspace asynchronous-I/O ABI is implied.

### AHCI slots and DMA staging

Each AHCI port starts with 32 ordinary generation-tagged slots and grows on demand,
with two dedicated writeback slots. Both classes support transfers up to 64 KiB. Both classes share one
ledger. Flush cannot overtake preceding work. Ordinary submission allocates staging;
writeback submission uses two boot-allocated 64-KiB buffers, permanently bound to
the reserved slot IDs. These buffers are CPU staging, separate from the DMA arena.

Submission snapshots writes into owned staging;
reads copy into the caller's buffer only after successful completion. A caller
may release its original write buffer after submit returns. Waiting and memory
allocation occur in ordinary thread context. No descriptor/VFS locks are involved.
The initial driver copies through a fixed DMA arena; zero-copy and NCQ are later
optimizations, not promises of this API.

The arena has 17 boot-owned pages per populated port: one command/FIS page and
16 data pages. Individually mapped physical pages form a contiguous IOVA window;
physical contiguity is unnecessary. IDENTIFY, LBA48 FIS and PRDT encoding use the
same checked helpers tested on the host. The command table fits 168 scatter/gather
descriptors in its control page.

The contiguous staging path uses one descriptor. READ/WRITE DMA EXT and an advertised
cache-flush command are the only runtime commands. The codec supports 512- and
4096-byte logical sectors; the current QEMU IDE fixture accepts only 512-byte
logical sectors, so 4096-byte logical sectors have host coverage only.

Queued cancellation produces a terminal result without hardware publication.
Active cancellation is refused. Releasing completed/cancelled requests frees
ordinary staging or makes the reserved slot/buffer reusable;
stale or double releases fail. A full queue returns `busy` without publication.
An uncertain request cannot be released or retried under the same identity.

The registered block API also owns physical-medium admission. Each device has
one atomic `MediaGate`, on its own cache line. Read leases exclude all write and
flush submissions, including the reserved writeback class; rejected requests
return `busy` before the backend is called. Mutations acquire a charge before
calling the backend and retain it through queued/active/completed states until
successful request release. Failed submission rolls the charge back; cancellation
or observing completion alone does not. Quarantined requests therefore continue
blocking read admission. Read requests remain available. AHCI's direct transport
entrypoints are private: runtime clients use the common block API.

## Error and containment policy

AHCI allows two seconds for IDENTIFY and data transfers. FLUSH CACHE and
FLUSH CACHE EXT get 15 seconds because they can drain many earlier writes.
This matches the first [Linux libata flush interval](https://github.com/torvalds/linux/blob/master/drivers/ata/libata-eh.c).
The worker uses one deadline per command and checks the hardware slot again
after waking. A timer racing a completed command still requires successful
task-file status, byte count and IOMMU checks.

ATA errors, failed flushes, outstanding commands at timeout and
attributed IOMMU faults permanently close controller admission. Containment
disables controller interrupts and clears bus mastering with readback. It retains
all DMA backing and uncertain request staging; clearing BME alone does not prove
that issued DMA has drained. There is no automatic reset, replay or recovery.
Pending queued work is cancelled. A timed-out write remains uncertain even if
hardware later completes it.

A device completion alone is insufficient: rejected DMA can still be followed by
a device completion interrupt. The worker waits for pending hardware fault records
and the shared consumer's attribution interval before publishing success. There
is one consumer per IOMMU unit, shared with existing userspace device services.
Attributed AHCI faults contain storage while unrelated NIC service remains usable.
Overflow contains every admitted owner on that unit and preserves translation,
interrupt remapping and backing. Unknown requesters and malformed fault intake
retain the existing fail-stop policy. Unrelated units are not reset.

A successful flush means the device reported its advertised cache-flush command
complete. Emulator tests verify that command was issued and that written bytes
survive abrupt QEMU termination. This is functional host-file evidence, not proof
of a physical drive's power-loss behavior.

## Partition discovery and read-only views

`partition.hpp` supplies a bounded, allocation-free parser over a checked byte
reader. The caller supplies scratch storage. A production `ReadOnlyView` enforces
stable media during discovery; other reader providers must supply equivalent
stability. Only a complete successful scan replaces the output catalog; errors
leave the prior result intact. A catalog is descriptive and grants no device or
mount authority. Normal boot selects its configured root; userspace can explicitly probe/mount
additional volumes or apply `/etc/fstab` through [mount administration](mount-filesystems.md).

The supported profile is four primary MBR entries or GPT 1.0 with 92-byte headers,
128-byte entries and at most 128 slots. Logical sectors may be 512, 1024, 2048 or 4096 bytes.
GPT requires a protective MBR, both CRC-checked headers, matching disk identity
and usable ranges, identical CRC-checked entry arrays, unique nonzero partition
identities and nonoverlapping in-range extents. Both table areas reserve at least
16 KiB. Original one-based slot numbers survive holes. GUID bytes and attributes
are retained; partition labels are not exposed. MBR CHS fields are ignored.
All nonempty MBR records must have a type, a nonzero bounded extent and a valid
active flag. Empty entries must be all zero in this initial strict profile.

Hybrid MBRs, extended MBR chains, GPT extensions/larger arrays and damaged or
disagreeing GPT copies are refused. Discovery does not repair a disk or silently
fall back from a protective MBR to legacy partitions. Missing signatures report
an absent table; whole-disk filesystem probing requires a separate explicit choice.
The layout follows the [UEFI partition format](https://uefi.org/specs/UEFI/2.10_A/05_GUID_Partition_Table_Format.html),
with the stricter admission bounds above.

### Partition view ownership

`partition_view.hpp` provides kernel-only `ReadOnlyView` objects over a registered
device. Admission returns EBUSY if the cache's writeback mutex is occupied; it
does not wait behind an in-progress flush. The first view takes a media read lease
under that mutex,
refuses pinned/dirty/failed cache state, and invalidates all clean pages for that
identity before publishing a frozen cache epoch. This removes stale pages left
by earlier raw writes. Admission failure releases the media lease and preserves
existing pages; it neither drains I/O nor silently flushes or discards dirty data.
Callers can explicitly finish/release requests or flush dirty data and retry.

Each slice owns the physical disk's shared metadata-cache identity and
uses absolute byte offsets. Unaligned starts/ends never create a second cache
identity or expose bytes outside the slice. Slices survive parent-view closure;
an empty read at EOF succeeds, while crossing EOF fails before copying. Reads
hold one page lease at a time.

An I/O failure may leave a copied prefix, so a
parser must publish only on complete success. Whole-device size follows the
reported logical sectors. On a partial last cache page, reads zero the padding
and writeback submits only the sectors present on the device.
[Linux block-device capacity](https://github.com/torvalds/linux/blob/v6.12/block/bdev.c#L419-L425)
Opening/closing the same view concurrently is unsupported; immutable views may
serve concurrent reads while their owner retains them.

Further views/slices increment the frozen-owner count and share the same stable
epoch without invalidating pages again. Cached writable pointers are denied while
frozen; `cache::flush` returns EROFS without recording a sticky failure. Closing
the last owner thaws the cache and releases media admission. All file/inode/cache
backing derived from a mounted filesystem must retain its owning view until
final reclamation. Whole-disk frozen views still exclude writes to every partition. Selected
`open_partition` views instead use shared-medium sessions, allowing readonly and
writable filesystems on disjoint extents without duplicate physical caches.

WritableView::open_disk retains exclusive whole-medium admission for trusted raw
fixtures. Filesystem factories use selected volume leases and aggregate inode
sector masks across domains, including shared boundary pages. See
[mount administration](mount-filesystems.md) for authority, instance lifetime and
normal unmount. These APIs expose no raw userspace handles. External media
replacement and hotplug remain future work. Hardware ownership/IOMMU isolation
must already be established; software leases cannot constrain an external writer.

### Parser and device qualification

`make test-partition` runs the production parser with ASan/UBSan and kernel flags,
using independent Python/zlib fixtures, malformed tables, checksummed semantic
errors, failed reads, output rollback and range arithmetic. It is part of `make test`.
`make test-partition-tools` additionally requires util-linux `sfdisk`; it verifies
the generated fixtures and feeds util-linux-generated MBR/GPT tables back through
the production parser at both sector sizes. It operates only on temporary files.

Run `test-partition-io` and `test-partition-io-uefi` sequentially for both
`IOMMU_TEST_VENDOR=amd` and `intel`. The AHCI test profile `partitions` reads a
GPT disk and an MBR disk through actual DMA/IRQ and the shared cache, checking
unaligned slices, parent closure, aliases and EOF rejection. The host compares
every byte afterward. Two KVM CPUs, a live NIC service and keyboard progress
are required.

Live sectors are 512 bytes; 4-KiB sectors retain host coverage only.
The fixtures end one sector into a cache page. The MBR fixture writes, flushes,
reopens and restores the last two sectors, crossing the final page boundary.

The admission fixture also writes/restores a scratch sector outside partitions,
proves stale-cache invalidation, dirty/pinned refusal, completed-request retention,
ordinary/reserved mutation rejection and protection through last-slice closure.
The host still requires byte-for-byte original contents at the end.

AHCI failure tests require retained uncertain mutations to reject read admission.
`test-media-gate` exercises concurrent reader/mutation exclusion under sanitizers.
`test-block-device` checks the integrated backend call and request-charge lifecycle.
Evidence is under `BUILD_DIR/partition/results`. Find util-linux reports under
`BUILD_DIR/partition/tools`. The [FAT32](fat32.md) and [ext2](ext2.md) read-only backends use these views.

## Block transport validation

Run the host helpers under ASan/UBSan and compile them with kernel flags.

```sh
make -j32 test-block test-block-device test-media-gate test-ahci-protocol test-fw-cfg
```

These are included in `make test`. Run VM targets sequentially.

```sh
make -j32 test-ahci IOMMU_TEST_VENDOR=amd
make -j32 test-ahci-uefi IOMMU_TEST_VENDOR=amd
make -j32 test-ahci IOMMU_TEST_VENDOR=intel
make -j32 test-ahci-uefi IOMMU_TEST_VENDOR=intel
```

Each target builds a production image with `AHCI_TEST=1`. The test-only
fw_cfg selector grants no IOMMU authority. Ordinary `AHCI_TEST=0` builds
contain no injection entrypoint.

| Profiles | Platforms |
| --- | --- |
| Normal I/O, attributed command-page fault, data-page fault-log overflow | Both with a NIC and without one to exercise the separate platform fault consumer. |
| Write error, delayed completion and timeout, flush error, merged-group refusal | With an isolated NIC. |

The runner uses two disposable 16-MiB raw disks and two KVM CPUs.
The [power tests](power.md) cover power-button SCI delivery separately.
It checks real IRQs, reads/writes, bounds, queued flush ordering, concurrent
producers, write-buffer snapshots, queue growth/cancellation, retained uncertain
backing, BME readback, late completion, untouched disk extents, keyboard
progress and NIC admission.
The normal profile checks both directions of cache admission pressure.
The storage-only run also delays a successful flush by three seconds and
verifies the delay in QEMU block statistics. The same delay on a write
must trigger containment in the timeout profile.

| Held resources | Required behavior |
| --- | --- |
| All prepaid tickets, with their completions still owned by the caller | A cold metadata page arrives through the ordinary queue with the original bytes intact. |
| More completed ordinary requests than the initial queue size, with new staging denied | Concurrent metadata readers share prepaid storage. The cache can still read, write back and flush. |

Host queue tests verify
that reserved requests retain FIFO order and reject transfers over 64 KiB (or the smaller device limit).
Unit overflow closes NIC admission too; group refusal stops before DMA activation.

The two-controller fixture places one disk behind each isolated root port and
checks both controllers through PCI readback. Its I/O-error profile checks that
containment clears bus mastering on the failed HBA while the peer continues
serving verified reads. Run `test-ahci-multi[-uefi]` and `test-ahci-multi-error`
for these cases.

The successful profile checks command traces for actual ATA flushes, then kills
QEMU without graceful shutdown and verifies data. No host block device, loop
mount or privileged disk operation is used.

Serial, command JSON, ACS/configuration/MMIO readbacks, traces and image/data
hashes remain under `BUILD_DIR/ahci/results`. Temporary disks are deleted after
the run. To qualify an `AHCI_TEST=0` image, invoke `tools/ahci_test.py --production`
with its `--disk`, `--vendor` and optional `--uefi --nic`; it expects discovery,
keyboard input and unchanged data. Debug builds should also run the normal profile
with `SELF_TESTS=1 SCHED_DEBUG=1`. Preserve existing NIC, unit-containment and
required MWAITX/AUTO/masked-fallback service regressions when changing ownership
or fault handling. None of these tests is a storage performance benchmark.
