# Kernel block I/O and AHCI

The first storage milestone provides kernel block requests and a bounded AHCI
backend. It does not yet mount filesystems, expose raw disk descriptors, or load
executables from disk. The remaining FAT32/ext2, VFS, ACL and privileged-exec work
is recorded in [the filesystem plan](filesystem-plan.md).

## Admission and boot

`AHCI_BOOT=1` explicitly enables the reviewed virtual provider. It defaults to
zero and requires normal IOMMU activation and live ACPI. The test launcher adds
one independent QEMU `ich9-ahci` behind an isolated root port; the chipset's boot
controller stays firmware-owned and blocked after takeover. Interactive launchers
do not add a data controller automatically. No physical AHCI provider is qualified.

The Q35 handoff reserves BAR5 and configuration ownership before programming the
controller. The shared boot-long group registry admits only the complete singleton
group, with catalog/path/ACS and unit coverage checks. Kernel ownership does not
bypass userspace device isolation. The domain enrolls before interrupt remapping
initializes, which is required by AMD-Vi's requester table construction. The driver
resets only its separately owned controller, identifies ATA disks, and registers
immutable block devices after activation succeeds. Initialization failure retains
claims/backing and stops the selected boot path.

Only one controller with at most six ports is supported. Each populated port has
one kernel worker pinned to the BSP and one active, non-NCQ command. Multiple
kernel threads, including other CPUs, can submit concurrently. Completion uses
ACPI `_PRT` routing and remapped shared INTx. The hard handler only acknowledges
status and signals sticky completions; it does not allocate, copy data or wait.

## Request and memory contracts

`kernel/include/kernel/block_device.hpp` defines the transport-independent
registry and submit/cancel/wait/release API. Registration has a single boot writer;
identities are never reused. Callers own their handles and must not release a
handle concurrently with another operation on that handle. Requests validate
sector arithmetic, device bounds, transfer size and flush support before dispatch.

Each port has 32 ordinary generation-tagged slots with a 64-KiB transfer limit,
plus two dedicated writeback slots with a 4-KiB limit. Both classes share one
FIFO; flush cannot overtake preceding work. Ordinary submission allocates staging;
writeback submission uses two boot-allocated page buffers, permanently bound to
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
same checked helpers tested on the host. READ/WRITE DMA EXT and an advertised
cache-flush command are the only runtime commands. The codec supports 512- and
4096-byte logical sectors; the current QEMU IDE fixture accepts only 512-byte
logical sectors, so 4096-byte logical sectors have host coverage only.

Queued cancellation produces a terminal result without hardware publication.
Active cancellation is refused. Releasing completed/cancelled requests frees
ordinary staging or makes the reserved slot/buffer reusable;
stale or double releases fail. A full queue returns `busy` without publication.
An uncertain request cannot be released or retried under the same identity.

## Error and containment policy

Commands have a two-second deadline. ATA errors, failed flushes, timeouts and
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
reader. The caller supplies scratch storage and keeps the medium stable during
discovery. Only a complete successful scan replaces the output catalog; errors
leave the prior result intact. A catalog is descriptive and grants no device or
mount authority. Normal boot does not automatically scan or mount data disks.

The supported profile is four primary MBR entries or GPT 1.0 with 92-byte headers,
128-byte entries and at most 128 slots. Logical sectors may be 512 or 4096 bytes.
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

`partition_view.hpp` provides kernel-only `ReadOnlyView` objects over a registered
device. Each slice owns the physical disk's shared metadata-cache identity and
uses absolute byte offsets. Unaligned starts/ends never create a second cache
identity or expose bytes outside the slice. Slices survive parent-view closure;
an empty read at EOF succeeds, while crossing EOF fails before copying. Reads
hold one page lease at a time. An I/O failure may leave a copied prefix, so a
parser must publish only on complete success. The current whole-device cache
adapter requires capacity divisible by 4 KiB; partition extents need not be.
Opening/closing the same view concurrently is unsupported; immutable views may
serve concurrent reads while their owner retains them.

These views expose no writes, raw userspace handles or filesystem mounts. They do
not yet implement raw-write exclusion or mount claims: trusted callers must keep
external writes and table changes quiescent while discovering/using them. That
gate must be enforced by filesystem admission before disks become user-visible.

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
every byte afterward. Two KVM CPUs, a live NIC service and keyboard/SCI progress
are required. Live sectors are 512 bytes; 4-KiB sectors retain host coverage only.
Evidence is under `BUILD_DIR/partition/results`; util-linux reports are under
`BUILD_DIR/partition/tools`. No FAT32/ext2 parser or filesystem mount is included
in this checkpoint.

## Block transport validation

Run host helpers under ASan/UBSan and compile them with kernel flags:

```sh
make -j2 test-block test-block-device test-ahci-protocol test-fw-cfg
```

These are included in `make test`. Run VM targets sequentially:

```sh
make -j2 test-ahci IOMMU_TEST_VENDOR=amd
make -j2 test-ahci-uefi IOMMU_TEST_VENDOR=amd
make -j2 test-ahci IOMMU_TEST_VENDOR=intel
make -j2 test-ahci-uefi IOMMU_TEST_VENDOR=intel
```

Each target builds a separate production image with `AHCI_TEST=1` and runs seven
profiles with a NIC: normal, write error, delayed completion/timeout, data-page fault-log
overflow, attributed command-page fault, flush error, and merged-group refusal.
Normal I/O, attributed fault and overflow profiles then repeat without a NIC
to qualify the separate platform fault consumer. The test-only fw_cfg selector
does not authorize IOMMU takeover. Ordinary
`AHCI_TEST=0` builds contain no injection entrypoint.

The runner uses two disposable 16-MiB raw disks, an isolated NIC and two KVM CPUs.
It checks real IRQs, reads/writes, bounds, queued flush ordering, concurrent
producers, write-buffer snapshots, queue exhaustion/cancellation, retained uncertain
backing, BME readback,
late completion, untouched disk extents, keyboard/SCI progress and NIC admission.
The normal profile also fills all 32 ordinary slots with retained completed
requests, denies ordinary staging allocation and requires real shared-cache
read/write/flush to complete through the reserved slots. Host queue tests verify
that reserved requests retain FIFO order and reject transfers over 4 KiB.
Unit overflow closes NIC admission too; group refusal stops before DMA activation.
The successful profile checks command traces for actual ATA flushes, then kills
QEMU without graceful shutdown and verifies data. No host block device, loop
mount or privileged disk operation is used.

Serial, command JSON, ACS/configuration/MMIO readbacks, traces and image/data
hashes remain under `BUILD_DIR/ahci/results`. Temporary disks are deleted after
the run. To qualify an `AHCI_TEST=0` image, invoke `tools/ahci_test.py --production`
with its `--disk`, `--vendor` and optional `--uefi --nic`; it expects discovery,
keyboard/SCI and unchanged data. Debug builds should also run the normal profile
with `SELF_TESTS=1 SCHED_DEBUG=1`. Preserve existing NIC, unit-containment and
required MWAITX/AUTO/masked-fallback service regressions when changing ownership
or fault handling. None of these tests is a storage performance benchmark.
