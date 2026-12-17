# Native hardware observation

`include/tunix/hardware_info.h` defines native syscall 550 and libc
`tunix_hardware_query`. Initialize version=1, bytes=sizeof(query), a query kind,
and zero all other fields. Successful requests return at most eight typed records,
a boot-local generation and continuation cursor. Repeat the returned query until
count=0. Reset generation and cursor to zero to begin another traversal. A cursor
is opaque. USB resumes after the last published device identity in its index.
Withdrawn devices can leave gaps between identities.

| Inventory | Generation and traversal |
| --- | --- |
| CPU, PCI and their details | Generation 1 after boot publication. The original CPU/PCI strides and 760-byte query layout are preserved. |
| BLOCK and BLOCK_DETAIL | Share a generation. Registering a new disk identity advances it. |
| USB | Has its own generation. Reusing a slot yields a fresh identity. |
| BLOCK_MEDIA and PARTITION | Share a generation for medium and partition changes. Partition groups follow medium order and the medium's partition count, so `lsblk` can join both snapshots in one pass. A new media view receives a fresh identity. |

A mutable traversal that changes returns `EAGAIN` without copying an
inconsistent page. Restart with generation and cursor zero. Identifiers never
wrap and convey only boot-local observations. Detail, block, USB and partition
kinds extend the original query union.

Malformed sizes, versions, kinds, reserved fields and out-of-range cursors return
EINVAL; failed user copies return EFAULT and may partially modify output.
Ordinary unconfined processes may query; capability mode returns EPERM. There is
no delegated observation descriptor yet. Extra syscall arguments are rejected.
No query performs hardware accesses or confers device-control authority.

## CPU and PCI

CPU records use dense logical CPU indexes, firmware APIC IDs, CPUID vendor and
signature, core/package identity, sibling/LLC membership masks and LLC size.
Unknown topology has clear validity bits; fallback singleton masks do not prove
physical topology. Core IDs are APIC IDs shifted by the known SMT width, and
therefore include package identity. The base advertisement includes PCID, INVPCID,
WAITPKG, MWAITX, CLFLUSHOPT and PREFETCHW. The enabled mask reports active PCID/CET.

CPU_DETAIL joins by logical CPU ID. It copies the 48-byte CPUID brand string,
a bounded extension summary (AVX/AVX2/AVX512F, BMI1/BMI2/ADX, FSGSBASE, PKU, SHSTK,
RDPID, ERMS/FSRM, XSAVEC, AES and SHA), the selected saved-state mask and qualified
common-TSC frequency. Brand text is fixed-width and need not contain a NUL.
The kernel captures CPUID data on each owning CPU during admission; a query
never samples the CPU that happens to execute the syscall. Advertisement alone
never means the OS enabled an instruction or its required state.

`lscpu` additionally reports `process_usable_waits`, libc's fault-contained startup
CPL3 execution probe gated by common-TSC qualification (bit 0 MWAITX, bit 1 WAITPKG).
It belongs to the reporting process, not a per-core hardware timing measurement.
It does not prove useful sleep duration, monitored-store wakeup or absence of
VM exits. Those still require the existing service/hardware validation suites.
The feature summary is intentionally finite; it is not an exhaustive CPUID dump.
Cache levels beyond LLC remain future work.

PCI records include boot-local observation IDs, segment:BDF, numeric vendor and
device IDs, class/revision, parent bridge address when known and diagnostic-only
status. PCI_DETAIL joins by observation ID and reports unique parsed capabilities
and ambiguous capabilities independently. Presence does not mean MSI, ACS, ATS or
another feature is active. Public bit assignments do not depend on private enum
numbering.

Parent indexes become addresses, never pointers. JSON uses null for
an unknown parent. Overall complete/partial/unavailable status comes from PCI
discovery; absence of records is not evidence of complete discovery.
BAR addresses, raw config bytes, serials, grant tickets and service authority are
not exposed. Live provider binding remains pending; eligibility is not binding.

## Block and USB

BLOCK reports registered immutable block devices: boot-local ID, sector count,
logical sector size, maximum request size, writable support and flush support.
`disk0` labels registry entry zero; it does not promise a `/dev/disk0` node.
Writable support is geometry, not permission to write, mount state, or health.
The inventory covers admitted block backends, including USB attachments. Offline USB identities remain visible.
No query reads sectors or bypasses whole-medium admission.

BLOCK_MEDIA gives each registered disk an explicit catalog-known flag and an
observational lease identity. PARTITION lists copied MBR/GPT entries from those
known catalogs: original partition numbers (including holes), sector extents,
logical sector size, format, selected-view state, filesystem kind and mount device
identity. Both mutable kinds use one shared generation so callers can collect a
consistent combined snapshot. Unknown catalogs are not reported as empty disks.

Whole-disk WritableView discovers under its exclusive epoch. Selected volume
leases share a medium session, which owns and publishes one validated catalog
until the last volume retires. Namespace attachment counts update mounted/root
observations without probing disk bytes.

ReadOnlyView can publish under its whole-medium
freeze; independent frozen readers and their slices share reference-counted catalog
identities. Releasing one reader leaves the catalog intact until the final
publishing reader/slice retires. Repeated discovery in the same frozen epoch
preserves IDs. An unscanned view does not invent metadata.

A whole-medium write withdraws metadata before cache
mutation. Once the view selects an exact validated catalog entry, bounded writes
cannot reach the table and metadata can remain published.

Close withdraws before
returning ownership; failed close/poison can retain metadata with a failure flag.
That flag reports a known view failure, not comprehensive drive-health telemetry.
Identity and generation exhaustion cannot wrap: exhausted generation reads fail
with EOVERFLOW, and withdrawal still clears claims before medium reuse.

Ext4, ext2 and FAT32 publish the filesystem kind after a successful open.
A partition type code alone cannot establish it. VFS mount attach/detach updates the mounted flag during the
actual topology transition. Busy unmount leaves it set; detach with retained files
clears it while preserving catalog ownership until those files retire.

Boot-root
publication marks `/`; other mounts expose their native st_dev identity and an
attached flag. Arbitrary mount paths and filesystem/mount associations for shared read-only
views remain pending; their partition catalogs are supported. Currently unowned
or unscanned disks have unknown catalogs even if an earlier temporary parser
observed them. No historical scan
is presented as a current table.

### Reading disk and USB observations

`lsblk` takes a bounded generation-consistent metadata snapshot before output,
retrying changes up to four times. JSON nests partition records under each disk
and distinguishes `partitions_known:false` from a known empty table. Human output
shows `disk0p1`, filesystem kind and `/` for the actual boot root. Names remain
observational labels, not device nodes. The command sizes its snapshots from the reported inventory and checks identities
before emitting output.

USB reports validated device descriptors from managed xHCI transports,
independently of the privileged HID report interface. Hubs and devices without
supported class drivers are visible. Records contain controller ordinal, root port,
hub route, slot, depth, vendor/product/revision, USB version, device class tuple,
configuration count and speed in **kilobits per second** (including 1500 for low
speed). No string-descriptor serials, raw input, control requests or grant handles
are exposed. Interface-class summaries remain future work.

The descriptor/ready/hub/retained flags distinguish enumeration progress from
transport retirement. Ready means descriptor/configuration processing completed;
it does not promise an application driver. Withdrawal follows proven Disable Slot
completion. Uncertain retirement retains a record marked retained; controller
failure marks coverage partial. This metadata does not control DMA reclamation.
A short IRQ-masked lock protects only bounded copied metadata, with no hardware
operations, allocation, waits or userspace copies under it.

The query covers **managed xHCI transports**, including directly attached
SuperSpeed devices. With zero enrolled controllers it reports unavailable.
`lsusb` prints this scope, allocates its snapshot from the observed count, and retries a generation change up to four times. Repeated
churn fails without printing a mixed listing. The kernel sizes the observation registry from the enrolled controller count.
Each controller currently supplies eight transport slots.

## Commands and validation

`lscpu`, `lspci`, `lsblk` and `lsusb` accept no options or `--json`. Text sanitizes
control bytes and uses '?' for unknown CPU topology. JSON contains numeric masks
from the public header; validity bits distinguish unavailable from measured zero.
JSON version 1 denotes the output schema. Exit status is 0 for complete output,
1 for partial/unavailable discovery or query/output failure, and 2 for usage
errors.

There is no automatic pager or network-based ID database lookup.
All four commands share the native utility ELF with argv[0] dispatch. Embedded
/bin exposes them; fresh roots install them. Existing persistent roots can use
/recovery/bin. Selectable columns, filters and friendly ID databases remain pending.

`test-hardware-commands` runs production rendering with deterministic paginated
providers under ASan/UBSan. It parses JSON and checks text sanitization, fixed-width
model strings, denied/partial queries, USB restart/churn and option errors.
`test-usb-inventory` checks the production metadata registry's bounds, pagination,
stale generations/identities, slot reuse, controller state and withdrawal.
The live process-info suite exercises all query kinds, invalid requests,
confinement and command exec.

The disk-root test exercises BLOCK/MEDIA/PARTITION, verifies the root st_dev
association, and executes lsblk while ext2 owns the medium. `test-block-observation`
checks the production metadata registry under sanitizers. Partition-I/O tests
check shared-reader/slice retention, whole-disk mutation and final-owner invalidation; ext2/FAT32 write tests
check publication, busy unmount, detach with retained files and final withdrawal. USB runtime tests run lsusb before and after
three unplug/replug cycles, checking hubs and fresh observation IDs.

These are functional emulator results. New queries do not qualify physical
providers or replace N100 tests. Validation transcripts stay under BUILD_DIR,
not in Git; see the work plan for the latest run status.

## Follow-on inventory work

Live PCI binding must be published by acquisition/grant/retirement owners, never
inferred from matching policy or firmware reservations. Observation identities
remain distinct from device authority. Arbitrary mount-path reporting must follow
current namespace topology rather than cached names. Broader CPU feature coverage,
USB interface summaries and selectable columns/filters are separate extensions;
inventory coverage follows the controllers and ports admitted by each platform.

Logging, paging, runtime loading and optional compatibility views are implemented;
see [kernel logs](kernel-log.md), [BusyBox](busybox-port.md),
[runtime loading](runtime-loader.md) and [compatibility](observation-compatibility.md).

BLOCK_DETAIL joins BLOCK by boot-local identity and copies transport, PCI location,
AHCI port/NVMe namespace ID and sanitized model/serial strings. `lsblk` reports
these fields in text and JSON. They are descriptions, not persistent unique keys
or authority to access raw media. Existing query sizes and record strides remain
unchanged.
