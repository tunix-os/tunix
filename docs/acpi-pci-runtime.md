# ACPI EC, PCI INTx and boot allocation

This is the bounded virtual-platform integration added in October 2026. The
mechanisms use firmware and topology data; configuration writes require a
reviewed handoff provider. Native `_OSC` ownership, hotplug, power management,
suspend/wake, and physical device assignment remain outside this change.

## Embedded controller

`kernel/firmware/ec_protocol.cpp` implements RD_EC, WR_EC and QR_EC byte
transactions. A transfer is at most eight little-endian bytes in the 256-byte
EC address space. IBF/OBF handshakes share one 100-ms deadline for the entire
transaction. The adapter waits after writes to accommodate IBF assertion; it
never spins with interrupts masked. A timeout, failed I/O or stale output
latches uncertainty: later calls cannot replay commands or discard bytes to
pretend the controller recovered.

Each EC owns its ports, GPE handler and query work item for the boot lifetime.

| Firmware description | How Tunix binds the controller |
| --- | --- |
| ECDT present | Install a handler before AML namespace loading, then reconcile identity, ports, GPE and UID against the namespace PNP0C09 device. |
| Namespace-only EC | Install the scoped handler before `_INI`. String UIDs are supported. |
| `_CRS` | Require the data port followed by the one-byte command/status port. Refuse overlapping claims and MMIO controllers. |
| Integer `_GPE` | Select the FADT event. |
| Two-element `_GPE` package | Use the referenced block and bit for handler installation, enable and completion. The block must already be registered with uACPI. |

Transactions serialize through a sleeping mutex and acquire the firmware global
lock when `_GLK` requires it. Early ECDT traffic conservatively takes that lock.
The GPE handler defers queries through a preallocated uACPI work item; it keeps
the source masked until queries and `_Qxx` execution finish. AML executes with
the EC/global lock released, allowing `_Qxx` to access EC fields. After 64 queries the worker requeues itself, retaining the GPE
mask and allowing other work to run until the backlog drains. Existing callback drain and SCI/remapper pause contracts
cover this work. Failed hardware initialization retains firmware state and stops.

The fork's opt-in `tunix-ec,id=ec0` Q35 device supplies real ports, EC RAM, ECDT,
`_REG`, early AML, `_INI`, and a host-triggered GPE query. Its `ecdt`, `global-lock`
and `stuck` properties exercise early/non-early initialization, locking and
retained-state timeout. QOM readbacks verify actual bytes and protocol errors;
serial markers alone do not pass. This fixture neither models SMM contention
nor qualifies physical EC firmware.

## PCI INTx and sharing

Full ACPI initialization selects the IOAPIC interrupt model using `_PIC` when
present. This does not request native PCI services through `_OSC`.
`pci::resolve_intx` reads the interrupt pin and resolves the nearest `_PRT`,
walking bridge namespace nodes by `_ADR` and applying PCI slot swizzling when
an ancestor supplies the route. Segment/root identity comes from the copied
namespace roots, not a fixed Q35 GSI. AML evaluation admission prevents overlap
with remapper pause. The resolver is read-only and publishes no IRQ authority.

Direct GSI routes and assigned, enabled PNP0C0F link devices are supported.
`SourceIndex` selects a resource descriptor, not an element of an IRQ array.
Exactly one level-triggered, shared interrupt must be assigned; firmware polarity
is honored. In particular, Q35's IOAPIC GSI links describe active-high delivery.
Duplicate matches, malformed tables, inaccessible AML and unassigned links fail.
The resolver does not select `_PRS` alternatives or invoke `_SRS`/`_DIS` to move
firmware links. Dynamic reassignment requires a future ownership policy.

`irq_shared.hpp` keeps stable route records indexed by discovered GSI. Subscriber
slots grow before IRQ exclusion and dispatch visits only live handlers. Controls run in an ordinary BSP-pinned thread; local IRQ
exclusion serializes handler membership with dispatch. Generation tokens reject
stale enable/remove operations. Each GPR-only callback inspects and acknowledges
only its own device and reports whether it claimed work. The IRQ core owns EOI.
The source must be quiescent before disabling/removing its subscriber. Peers
remain enabled; the last subscriber masks and retires the route. Failed retirement
retains route storage. A sequence of 1,024 unclaimed deliveries masks the line.

The live test uses two EDU sources routed to the same GSI through nested bridges,
then proves simultaneous source delivery, peer progress after removal, rejection
of stale tokens, final retirement/rebind, remapped PS/2 input and SCI progress.
Shared INTx is a kernel driver API; arbitrary userspace line sharing is not
exported without device-specific masking/acknowledgment authority.

## Resource parsing and allocation

Fixed `Memory24` and `Memory32` root resources complement existing fixed/address
resource descriptors. Memory24 units are converted before checked arithmetic.
Dynamic, translated and subtractively decoded windows remain refused rather
than flattened into physical addresses.

`pci_allocation.hpp` separates placement from hardware programming. A trusted
provider supplies a complete quiescent, unassigned subtree, available apertures,
exclusions and a free bus interval. The pure planner sizes its workspace from the discovered nodes in
depth-first order, nested bridge windows and IO/nonprefetch/prefetch BARs. It
checks power-of-two alignment, BAR slot occupancy, forwarding granularity,
address-width limits, interval exhaustion and arithmetic overflow.

Memory and
prefetch allocations conflict in the same physical address space. IO forwarding
is initially limited to 16 bits, nonprefetch forwarding to 32 bits, and prefetch
forwarding supports 64-bit BARs. Bridge-owned BARs are left unassigned and their consumers must remain idle;
placing those BARs is not supported.
The allocator can conservatively fail if one contiguous block per resource class
cannot fit; it does not search every possible packing permutation.

### Programming a planned subtree

1. Retain ownership claims and establish quiescence. Check device identities and verify the initial disabled, unassigned configuration. Unknown hardware is never sized destructively.
2. Program bus routing and BARs, checking readback. Then program forwarding windows and decoding. Keep BME clear.
3. Treat the first write as publication. A later mismatch retains the claims and reports uncertainty. Speculative rollback could overwrite unknown device state.
4. Build the immutable catalog/resource tree only after success. It observes the programmed state independently.

`PCI_BOOT_ALLOCATE=1` opts into the first reviewed provider. It requires the
explicit KVM/fw_cfg assertion `opt/tunix/pci-allocation=segment1-edu-v1`, the
bounded fork's segment-1 ECAM/MMIO root, and one reset root port with a reset EDU.
The AMD unit's separate control function is recognized but never owned or altered
by this provider. Unknown root devices refuse the handoff. Configuration/bus
claims cover the root port and downstream bus interval; MMIO claims precede
writes and survive failures. A final resource-tree claim retains the EDU BAR.
No device grant or DMA activation follows this allocation fixture.

The live runner starts from reset bus numbers and an inaccessible downstream
endpoint. It performs no host configuration writes. Kernel allocation must make
the endpoint discoverable at 0001:01:00.0 and readable through its assigned BAR;
host qtest verifies the real bridge/BAR/command registers and EDU identity. Bad
launch profiles and extra root devices must refuse without changing configuration.
An unexpected downstream function is detected as soon as bus routing exposes it;
configuration/bus claims stay retained, with BARs and decoders still disabled.
This differs from the older DMA/multi-segment fixtures, which deliberately assign
the second segment from host qtest before boot.

## Validation

Run VM targets sequentially, with `IOMMU_TEST_VENDOR=amd` and `intel`:

| Target | Evidence |
| --- | --- |
| `test-acpi-ec-protocol` | ASan/UBSan production EC byte protocol and failed-state retention |
| `test-acpi-resources` | Production descriptor parsing and bounds |
| `test-pci-intx-policy` | `_PRT` matching, link descriptors and shared subscriber generations |
| `test-pci-allocation`, `test-pci-allocation-io` | Placement invariants, high BAR programming, readback failures and retained uncertainty |
| `test-acpi-ec`, `test-acpi-ec-uefi` | Five real EC/GPE/AML profiles per firmware mode |
| `test-pci-intx`, `test-pci-intx-uefi` | Shared level interrupts through AMD-Vi/VT-d, peer retirement and keyboard/SCI |
| `test-pci-boot-allocation`, `test-pci-boot-allocation-uefi` | Real reset-to-assigned topology, no-write refusals and retained downstream uncertainty |

Host tests belong to `make test`; `check-gpr` covers production paths. Retain
serial, command JSON and qtest/readbacks under BUILD_DIR. Include normal NIC,
existing ACPI hardware/runtime and explicit MWAITX/AUTO/masked service regressions
when changing these boundaries. Emulator success is functional coverage only.

Protocol references: [ACPI embedded-controller commands](https://uefi.org/htmlspecs/ACPI_Spec_6_4_html/12_ACPI_Embedded_Controller_Interface_Specification/embedded-controller-command-set.html)
and [ACPI device configuration and PCI routing](https://uefi.org/htmlspecs/ACPI_Spec_6_4_html/06_Device_Configuration/Device_Configuration.html).

Final qualification on the 9950X covered AMD/Intel BIOS/OVMF for EC (20 profiles),
shared INTx (four profiles), and allocation (16 profiles), alongside normal NIC
production/traffic and default debug/self-test boots. Required MWAITX recorded
actual hardware attempts with zero PAUSE fallback; AUTO/masked fallback passed.
The existing ACPI runner now waits for complete panic records, detaches stdin
and captures command/screen/register evidence on failure. Earlier intermittent
pre-kernel OVMF timeouts remain recorded; their precise cause is unproven. The
final full UEFI ACPI suite passed at its original 45-second deadline.
See BUILD_DIR/platform-next/completion-evidence.json for this session's evidence.
