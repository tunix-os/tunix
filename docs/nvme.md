# Kernel NVMe storage

The NVMe backend implements the common [block API](storage.md); partitions,
cache, FAT32, ext2, ext4 and executable loading use the same interfaces as AHCI.
`NVME_BOOT=1` enables enrollment through a reviewed platform provider.
`make demo ROOT_TRANSPORT=nvme` builds a fresh ext4 root and opens the graphical
login for the TVVT desktop.
AHCI remains the default transport. No raw userspace disk nodes or hardware
queue mappings are exposed.

## Admission and supported devices

PCI class 010802 selects the conventional NVMe controller protocol. The virtual
handoff claims configuration and a bootstrap BAR0 window, masks MSI-X, stops
firmware queues and sizes the BAR under ownership. The device policy records
the discovered identity and measured extent. The singleton group, live catalog
path, ACS controls and remapper coverage must agree before ordinary acquisition.

Domains enroll blocked before interrupt remapping. The native VT-d path instead
consumes a retained whole-platform handoff, including shared groups. It rejects any
reserved DMA range for the storage requester and normally publishes read-only geometry.
The explicit persistence profile below admits only a verified partition write window.
Native qualification status is recorded in [the hardware report](n100-hardware.md).

Startup checks the CAP/VS register profile, 4-KiB host pages, conventional NVM
command set and doorbell bounds. VS must report 1.1 or later for driver startup; later major revisions pass the same capability checks. Identify validates queue-entry sizes, transfer
limits and active namespace IDs. Namespace IDs may be sparse. The decoder accepts a full 1,024-ID Identify page,
and the driver sizes stable namespace records to the identities admitted by the
block registry.

Only unshared namespaces with power-of-two logical sectors from 512 through 4096 bytes, no metadata and
no protection information are accepted. Discovery skips individual namespaces with
unsupported formats or shared ownership and continues through the active list.
A malformed list, failed Identify command, or absence of usable namespaces
refuses controller enrollment.
NGUID/EUI-64 are retained as descriptive Identify data, not authority.

The current MSI-X profile requires the table and PBA inside BAR0, disjoint from
active registers and doorbells and from each other. The available aperture
contributes to the queue negotiation. All vectors are masked during setup; only
configured queue entries are unmasked after remapping and lifecycle activation.
Admin commands use bounded polling during startup. Runtime completion is
interrupt-driven. Interrupt handlers increment a sticky sequence and wake a
worker; they never copy data, allocate or wait.

## Queues and memory

| Resource | Current bound |
| --- | --- |
| Controllers | Discovered PCI functions with admitted resources |
| Namespaces | Active IDs from paginated Identify results, validated against NN |
| I/O queue pairs | Negotiated against CPUs, controller, vectors, doorbells and the granted DMA budget |
| Ordinary transfer | Linux NVMe PCI’s 8 MiB ceiling, reduced by nonzero Identify MDTS |
| Request ledger | Per namespace/queue: one ordinary slot per usable SQ entry (minimum four) plus two prepaid writeback slots |
| Reserved transfer | Up to 64 KiB, reduced by Identify MDTS |
| Hardware command deadline | 5 seconds |
| Protected DMA window | Sized for the online CPU count and per-queue staging budget; page zero remains unmapped |

### Queue workers and DMA backing

Each I/O queue has a scheduler-managed worker, CPU-local MSI-X handler and independent
SQ/CQ and namespace ledgers. Submission selects a lane by current CPU modulo the
negotiated queue count; an encoded ticket retains that lane across caller migration.
The BSP control plane installs/retires the target CPU's vector through bounded
SMP RPC before enabling its hardware route. Retired vectors remain reserved on
their original CPU. Actual interrupt CPU masks are checked in the live fixture.

A controller reserves IOVA space for one I/O queue per online CPU. Each active
queue needs a doorbell pair, SQ/CQ backing and a remapped MSI-X vector. Set
Features negotiates the count with the controller before Tunix allocates queue
objects or per-namespace lanes. Each command slot owns staging pages for the negotiated payload and enough PRP
list pages to describe it. The worker emits sequential IOVAs directly into the
slot and links lists only when a transfer crosses a list boundary.

One- and
two-page transfers use inline PRPs. The driver divides the DMA budget across the negotiated queues. Queue depth
is limited by those funds and CAP.MQES, accounting for both rings in whole pages. CID and in-flight tracking are allocated
once at startup for the selected depth. The IOMMU populates page-table branches on
first use. After completion, each software ledger retains results until release.

Submission snapshots write bytes into CPU staging before accepting the request.
Ordinary staging borrows reclaimable operation storage; writeback staging is prepaid per lane. Workers
copy into owned DMA buffers and publish commands with an ordering fence before
ringing the doorbell. Available submissions and completions are batched without
waiting to accumulate a batch. Reads reach caller buffers only after validated
successful completion. Owned-RAM copies use the kernel ERMS/FSRM helper, with
no SIMD state requirement; MMIO retains volatile register access. There is no
borrowed-buffer or zero-copy contract.

Runtime `vm.storage_profile` enables bounded CPU/wall, staging-copy, queue and
completion diagnostics. See [the storage attribution report](storage-measurements.md#v157-nvme-layer-attribution)
for measurement limits and the current upstream filesystem/VM bottlenecks.
Having multiple queue pairs does not imply a caller keeps them occupied.

### Flush ordering across queues

A short namespace-wide epoch policy orders all its lanes. A flush charges a
barrier behind every previously admitted request; later requests can queue but
cannot publish until the flush completes. Ordering charges end at known completion
or queued cancellation, independently of retained result buffers. Cancelling a
queued flush retains its boundary until earlier charges retire, so two unfinished
epochs never alias. At most one pending barrier is admitted; another flush returns
`busy` without effects. Namespaces have independent ordering, and a successful
ordinary write alone does not imply persistence.

The namespace can answer a narrower question under the ordering lock.
Does it have any outstanding work or writes that might still be volatile?
The answer starts as unknown. A successful flush establishes a clean
baseline. An ordinary write on volatile media, a failed command or a
pending operation prevents the cache from relying on that baseline.

An FUA write makes **only its own bytes** durable. When the namespace is
already clean, a final isolated file write can use FUA. The cache checks
the namespace again at the next durability boundary. Competing traffic
can still require a physical flush. Devices without this proof use their
ordinary flush path.

Lane mutexes protect tickets and payload snapshots; they do not serialize copies
on other queues. The namespace ordering lock and controller lifecycle lock cover
only short bookkeeping. Allocation, copying and waits stay outside IRQ-masked
locks. Ordinary completion wakes its own queue; cross-queue wakeups are needed
for barriers/cancellation. Per-device activity retains capture-before-scan
semantics. Hardware CIDs and generation-tagged software tickets remain separate.

The shared cache pipeline negotiates commands against geometry and its prepaid
scratch capacity. Bulk requests use ordinary credits. If allocation is refused,
it splits the unsubmitted page spans into at most 64-KiB reserved requests; it
never replays accepted work. See [cache contracts](vm-cache.md).

Queue sharding, larger DMA arenas and remote completion vectors are qualified in
QEMU/KVM. The [November 7 N100 run](n100-hardware.md#canonical-cache-io-follow-up-qualification-2026-11-07)
also exercised the then-current four-queue, 256-KiB configuration through a 4-GiB
create/overwrite/read workload and verified persistence after clean reboot.
This is qualification of that board/controller, not general NVMe hardware coverage
or physical power-loss testing.

## Failure and power contracts

An invalid, unknown or duplicate completion poisons the queue. Timeout, lost
fault attribution or uncertain execution closes admission, cancels queued work
and quarantines active requests. DMA and staging remain pinned; clearing PCI
bus mastering is containment, not retirement proof. Late completion does not
re-enable a quarantined controller or authorize buffer reuse. Writes are never
automatically replayed, and automatic reset/recovery is not implemented.

A definitive command error is returned as I/O failure; the initial policy then
contains the controller conservatively. Current NVMe containment is unit-scoped:
all NVMe controllers attached to that engine stop. An attributed NVMe fault does
not independently revoke unrelated NIC grants; unit overflow still closes all
owners through the existing IOMMU fault dispatcher. Unknown requester traffic
retains the existing fatal policy.

Power control first freezes and commits writable filesystems, then invokes
boot-owned controller shutdown hooks. NVMe closes admission, drains accepted
work, requests normal SHN, checks SHST, disables EN and masks interrupts/bus
mastering. Backing remains retained. Any failure after filesystem clean-state
commit stops with storage frozen. See [power control](power.md).

## Root selection and validation

`ROOT_TRANSPORT=ahci|nvme`, `ROOT_UNIT` (AHCI port or NVMe NSID) and
`ROOT_PARTITION` select the attachment and one-based partition slot. Defaults
are AHCI port 0 or NVMe NSID 1, partition 1. Optional `ROOT_BUS`, `ROOT_SEGMENT`,
`ROOT_SLOT` and `ROOT_FUNCTION` constrain PCI location. Without a bus constraint,
multiple matching devices are refused; registry order never breaks ambiguity.
These are explicit boot-fixture selectors, not persistent GUID discovery.
Changing a selector grants no hardware or filesystem authority.

Run VM targets sequentially:

```sh
make -j32 test-nvme-protocol
make -j32 test-nvme IOMMU_TEST_VENDOR=amd
make -j32 test-nvme-uefi IOMMU_TEST_VENDOR=intel
make -j32 test-nvme NVME_TEST_CONTROLLERS=2 NVME_TEST_CPUS=4
make -j32 test-nvme NVME_TEST_PROFILE=timeout
make -j32 test-nvme-fat32
make -j32 test-nvme-ext2-uefi
make -j32 test-power-root ROOT_TRANSPORT=nvme
make -j32 test-power-root-uefi ROOT_TRANSPORT=nvme POWER_MIXED=1
make -j32 test-nvme-read-uefi
```

The raw fixture covers 512/4096-byte sectors, sparse NSIDs 3/9, write snapshots,
flush barriers, concurrent producers, repeated ring wrapping, retained results
and reserved progress with ordinary staging denied. Failure profiles are
`io-error`, `timeout`, `dma-fault`, `command-fault`, `flush-error`,
`bad-completion`, `overflow`, `group-denied` and `shared-namespace`.
The overflow fixture injects lost fault attribution while a request is active
and verifies containment of both controllers on the affected unit. The host independently
reads bus-master state and verifies whole-image effects after abrupt VM stop.
Timeout tests retain the request beyond the delayed completion window.

Filesystem fixtures reuse the AHCI test runner with `--transport nvme`, including
an independent NIC service and external filesystem checks. `POWER_MIXED=1`
adds an unused disk on the other transport and checks it remains untouched.
`test-nvme-read-uefi` checks the physical probe code on disposable read-only
FAT32, ext2 and ext4 images. `nvme-hardware-uefi` builds a read-only USB
shell payload. It never installs or selects a boot entry. Physical writes require
separately approved destination selection and qualification.

Host parser/queue tests use production code under ASan/UBSan. Runtime evidence
belongs under BUILD_DIR. Emulator functional coverage is not throughput,
latency, physical-device or power-loss qualification. Hotplug, multipath,
userspace rings, discard, registered buffers and advanced power management
remain outside this initial driver.

## Explicit native persistence qualification

`make -j32 nvme-persist-uefi NVME_PERSIST_PARTUUID=... NVME_PERSIST_FSUUID=...` builds
an isolated USB shell with `NVME_PERSIST_TEST=1`. Both identities are exactly 32
lowercase hex digits in raw on-disk byte order (GPT GUID fields use little-endian
encoding; filesystem UUID bytes use their ordinary order). No defaults identify
a physical disk. The target only builds; deployment remains separate.

Bootstrap requires an unambiguous NVMe NSID 1, valid primary/backup GPT, matching
partition GUID, zero partition attributes, matching filesystem UUID, exact TUNIX
label and an admitted clean ext2 or ext4 layout. The extent feature selects
the format validator. It grants no authority by itself. After validation,
the kernel retires its read leases, opens one
immutable, page-aligned write window and mounts that partition at `/mnt` with
nosuid. The embedded root and shell remain unchanged. No files are automatically
created, and no filesystem is formatted or repaired.

The backend checks each write against that window before staging or queue
publication. Closed windows and crossing/outside requests fail; GPT, other
partitions and unselected namespaces remain unwritable. The namespace's writable
geometry in this test build indicates conditional support, not unrestricted disk
permission. Flush retains normal namespace-wide ordering. The window is boot-only,
never transferable to userspace, and cannot replace whole-platform DMA authority.
Default native read-only builds cannot open it. Reboot/shutdown freeze and close
this mount through the normal power registry before controller shutdown.

`test-nvme-write-window` checks bounds, overflow, one-shot publication and identity
matching under sanitizers. With the same UUID arguments, `test-nvme-persist-uefi`
checks disposable ext2 and ext4 partitions over two guest boots, disk-backed shell execution,
external e2fsck and unchanged bytes outside the partition. A mismatched-identity
boot must refuse without modifying any disk byte. `IOMMU_TEST_VENDOR` selects the
virtual remapper; this fixture never opens a host block device.

## Installed N100 disk root

`make -j32 n100-root-uefi NVME_PERSIST_PARTUUID=... NVME_PERSIST_FSUUID=...`
builds `build/n100-root/images/tunix-root.efi` and the complete userspace tree.
It selects the reviewed N100 handoff, USB keyboard and NVMe namespace 1, GPT
partition 3. Both explicit identities use the raw-byte format described above.
The persistence gate verifies that the root selector matches its authorized
partition before opening the write window. The ordinary root owner then
activates it at `/`. An interrupted ext4 root first requires the signed
checker's [private recovery preview](ext4.md#recovery-and-boot).
The standalone `/mnt` qualification profile cannot perform that handoff.
Self-tests and diagnostic replay are disabled. Init retains its authenticated
embedded image; the shell, applications and libraries use the disk root, with
embedded `/recovery` retained. Writes remain restricted to the verified partition.

Create a host-side installation archive with:

```sh
python3 tools/root_bundle.py --programs build/n100-root/userspace \
  --loader build/n100-root/images/tunix-root.efi --root-uuid "$NVME_PERSIST_FSUUID" \
  --output build/root-bundle
```

For an existing ext4 destination pass `--filesystem ext4` when building
the archive. The bundle defaults to ext2 for existing installations.
The option selects the fstab type and does not change the volume.
The optional `--interfaces FILE` stages an explicit network policy before manifest
hashing. Without it, the archive retains the default loopback policy.

The archive includes the complete selected recovery inventory, the matching
`/lib/libc.so.1` for dynamically linked ports, disk conveniences,
`/tunix/installed/tunix-root.efi` and `/etc/tunix-install.json` with file hashes,
modes and symlink targets. Archive ownership is root; `/tmp` is mode 1777.
Neither command installs, mounts, formats or changes a host boot entry. Deployment
requires separately verifying the destination identities and clean filesystem,
installing the archive without following existing destination symlinks, and
verifying the manifest after copying. Preserve unrelated files and Linux boot.

`make -j32 test-nvme-installed-uefi` takes the same two identity arguments
and creates disposable GPT disks with those identifiers in QEMU. Use synthetic
values for this test. It checks clean boots of both formats, mismatched identity
refusal, interrupted ext4 recovery, persisted writes, copied executable contents,
external e2fsck and unchanged bytes outside the selected partition.
