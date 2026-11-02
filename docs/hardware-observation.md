# Native hardware observation

The approved broader delivery sequence is in [the work plan](hardware-observation-plan.md).
This document describes implemented behavior, not the entire planned interface.

`include/tunix/hardware_info.h` defines native syscall 550 and libc
`tunix_hardware_query`. Initialize version=1, bytes=sizeof(query), a query kind,
and zero all other fields. Successful requests return at most eight typed records,
a boot-local generation and continuation cursor. Repeat the returned query until
count=0. Reset generation and cursor to zero to begin another traversal. A cursor
is opaque: USB continuation can skip empty slots and need not equal the number
of records returned.

CPU, CPU_DETAIL, PCI, PCI_DETAIL and BLOCK inventories are immutable after boot
publication and use generation 1. USB is a copied mutable registry; publication,
state changes and withdrawal advance its generation. A changed USB traversal
returns EAGAIN without copying an inconsistent page. Restart with generation and
cursor zero. Identities are boot-local observations, never persistent identities
or device authority. USB slot reuse receives a fresh identity; IDs never wrap.
The original CPU/PCI strides and 760-byte query layout are preserved; detail and
block/USB kinds are additive union members.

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
numbering. Parent indexes become addresses, never pointers. JSON uses null for
an unknown parent. Overall complete/partial/unavailable status comes from PCI
discovery; absence of records is not evidence of complete discovery.
BAR addresses, raw config bytes, serials, grant tickets and service authority are
not exposed. Live provider binding remains pending; eligibility is not binding.

## Block and USB

BLOCK reports registered immutable block devices: boot-local ID, sector count,
logical sector size, maximum request size, writable support and flush support.
`disk0` labels registry entry zero; it does not promise a `/dev/disk0` node.
Writable support is geometry, not permission to write, mount state, or health.
The inventory includes only admitted block backends, not firmware-owned disks.
No query reads sectors or bypasses whole-medium admission. Partition catalog,
filesystem and mount associations remain pending owner-side publication; `lsblk`
currently lists whole disks only. It remains usable while ext2 holds write ownership.

USB reports all validated device descriptors from managed xHCI USB2 transports,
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

The query's coverage is **managed USB2 transports**, not every USB controller or
USB3 port on the machine. No enrolled controller is unavailable, not a complete
empty machine inventory. `lsusb` explicitly prints this scope, gathers up to 64
records before output, and retries a generation change up to four times. Repeated
churn fails without printing a mixed listing. The kernel's current registry has
two controllers and eight slots each, checked against xHCI's bounds at build time.

## Commands and validation

`lscpu`, `lspci`, `lsblk` and `lsusb` accept no options or `--json`. Text sanitizes
control bytes and uses '?' for unknown CPU topology. JSON contains numeric masks
from the public header; validity bits distinguish unavailable from measured zero.
JSON version 1 denotes the output schema. Exit status is 0 for complete output,
1 for partial/unavailable discovery or query/output failure, and 2 for usage
errors. There is no automatic pager or network-based ID database lookup.
All four commands share the native utility ELF with argv[0] dispatch. Embedded
/bin exposes them; fresh roots install them. Existing persistent roots can use
/recovery/bin. Selectable columns, filters and friendly ID databases remain pending.

`test-hardware-commands` runs production rendering with deterministic paginated
providers under ASan/UBSan. It parses JSON and checks text sanitization, fixed-width
model strings, denied/partial queries, USB restart/churn and option errors.
`test-usb-inventory` checks the production metadata registry's bounds, pagination,
stale generations/identities, slot reuse, controller state and withdrawal.
The live process-info suite exercises all query kinds, invalid requests,
confinement and command exec. The disk-root test exercises BLOCK and executes
lsblk while ext2 owns the medium. USB runtime tests run lsusb before and after
three unplug/replug cycles, checking hubs and fresh observation IDs.

These are functional emulator results. New queries do not qualify physical
providers or replace N100 tests. Validation transcripts stay under BUILD_DIR,
not in Git; see the work plan for the latest run status.
