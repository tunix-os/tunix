# Device protection and PCI/IOMMU implementation proposal

Current platform behavior (2026-10-24): normal boot uses general firmware-driven
read-only PCI inventory plus full persistent ACPI initialization, live regions,
resource reservations and SCI/GPE/Notify delivery. `_OSC` requests no native
control. `ACPI_RUNTIME=0` retains discovery-only operation. The Q35 resource and
activation harness remains separate; live EDU tests coordinate SCI remapping.
Historical D1-D6 and A1-A4 checkpoints below record their then-current defaults;
see A5 at the end for current contracts, validation and remaining physical gates.

Status: D0-D6 are implemented and qualified for the opt-in Intel VT-d/Q35
laboratory profile (2026-10-22). AMD-Vi completion and physical-platform
qualification remain deferred by explicit sequencing approval. The staged proposal
below records the broader design; the D5/D6 sections describe the narrower
implemented ABI, limits, tests and remaining gates. `include/tunix/device.h` is the
native version-1 descriptor protocol. Default boots grant no new device authority.

Build kernel-enforced device ownership around a group-scoped grant. Keep PCI
configuration, address translation, interrupt routing and revocation in the kernel;
let the userspace driver manage approved registers and queues within that boundary.
Start with read-only PCI discovery, then Intel VT-d and AMD-Vi implementations and
a QEMU DMA test service. Both backends remain an eventual requirement; shared ownership
contracts do not imply shared register or invalidation protocols. The detailed
[D0 contract](device-contract.md) defines lifecycle, operations and integration
rules; its pure helpers are used by the opt-in runtime adapter. Network
protocols and scheduler/wait
optimizations remain outside this milestone.

## Recommended first scope

| Decision | Proposed first implementation | Reason |
| --- | --- | --- |
| Platform | Q35 with virtual Intel VT-d and AMD-Vi, BIOS and OVMF; later physical qualification of both | Reproducible fault tests on the N100 without assigning a host device |
| IOMMU | Intel legacy-format translation and AMD device/I/O page tables, separate completion protocols; interrupt remapping in D4 | Both backends required in D3; capability-gated support independent of CPU model |
| DMA memory | Dedicated, zeroed, fixed-size objects; mappings frozen during an active grant | Avoid arbitrary-address pinning, COW hazards and live IOVA reuse |
| Interrupts | Kernel-programmed, source-validated MSI first | Avoid initial PCI INTx routing/sharing and MSI-X table exposure |
| Device test | QEMU EDU for register access, DMA and interrupts | Exercise protection before adding network-stack complexity |
| Physical PCI roots | Integrate a maintained AML implementation, preferably uACPI, before general assignment | Static MCFG enumeration alone cannot establish full platform resource ownership |
| Recovery | Revoke first; regrant only with proven isolation and reset completion | Driver exit or a timeout is not hardware completion |

IOMMU absence does not change the CPU admission baseline or prevent ordinary
BIOS/UEFI boot. It prevents sandboxed userspace DMA assignment. There is no
unprotected assignment fallback. Kernel-owned devices remain a separate policy.

## Existing code and required extensions

| Existing implementation | Reuse | Missing contract |
| --- | --- | --- |
| [ACPI parser](../kernel/firmware/acpi.cpp), [platform interface](../kernel/include/kernel/acpi.hpp) | Checked copied reads, MCFG/DMAR/IVRS records, checksums, bounded records, explicit errors | Root namespace/resources, requester-scope resolution, ownership negotiation |
| [Kernel device mappings](../kernel/include/kernel/virtual_memory.hpp) | Supervisor NX/UC mappings and acknowledged shootdowns | Physical resource claims and revocable user MMIO |
| [User memory](../kernel/include/kernel/user_memory.hpp), [shared objects](../kernel/ipc/shared_memory.cpp) | Frame references, region topology, checked copies, backing ownership | Dedicated DMA backing, device pins and non-inheritable/revocable region types |
| [IRQ routes](../kernel/include/kernel/irq.hpp), [PIT binding](../kernel/irq/user_irq.cpp) | Short hard handlers, sequence notifications, retirement | MSI sources, interrupt-remapping entries, grant-owned pollable events |
| [Descriptor authority](../userspace/include/tunix/capability.h), VFS/process retirement | Attenuation, pinned descriptions, process-incarnation ownership | Device-specific handles and owner-death revocation independent of last close |
| [Reference service](../userspace/services/reference/runtime.hpp) | Bounded dispatcher/workers, copied control, scoped launch, failure semantics | A driver-specific data plane and hardware lifecycle |

Ordinary FD-rights attenuation does not revoke existing mappings. Ordinary shared
objects are not DMA registrations. The PIT's single process-owned binding is a
bootstrap facility, not a general device manager.

The current kernel device-VA window is only 16 MiB. PCI config access should map
bounded windows/function pages rather than permanently mapping every ECAM aperture.
Any later expansion needs explicit VA/accounting changes. Memory initialization
currently precedes ACPI platform discovery; physical resource exclusion therefore
needs an early bounded reservation pass before affected RAM can enter allocation,
not a late promise to reserve already-used pages.

## Protection model and invariants

Treat a userspace driver as potentially compromised. It may issue arbitrary legal
register writes, program hostile DMA addresses, flood interrupts, retain handles,
exit mid-operation or lie about completion. Trust the kernel, the selected hardware
programming model and the platform's isolation implementation. Physically malicious
hardware, malicious firmware and protection against pre-kernel DMA are separate
threat models. Firmware bytes still require structural validation.

The following are admission and lifetime rules:

1. A device address or PID identifies an object; neither authorizes access.
2. Own the entire proven isolation group. Track reset dependencies separately.
3. All requesters/aliases belonging to a grant must be covered by its domain.
4. Userspace never controls raw config space, translation tables, bus mastering,
   bridge windows, interrupt destinations, ATS/PASID enablement or reset controls.
5. A DMA mapping holds backing and quota independently of CPU mappings and FDs.
6. Closing, unmapping, timing out or reporting completion cannot release hardware
   ownership. Reclamation requires the backend's successful containment/drain result.
7. Revocation prevents new operations and new mapping faults before retiring aliases.
8. Unknown topology, unsupported isolation or incomplete enumeration prevents grants
   for the affected hardware; no silently truncated inventory establishes safety.
9. Hardware faults and interrupt storms consume bounded kernel work/storage.
10. A new grant generation cannot reuse hardware resources until old activity is
    retired. A generation number does not stop an old DMA transaction.

## Kernel objects and authority

```mermaid
flowchart TD
    M[Trusted launcher or device manager] --> C[Manager control handle]
    C --> G[Group grant and generation]
    T[One-use launch ticket] --> G
    P[Bound driver process incarnation] --> G
    G --> D[DMA domain and requester set]
    G --> B[Dedicated DMA objects and IOVA leases]
    G --> R[Revocable MMIO regions]
    G --> I[IRQ event objects and remap entries]
    G --> Q[Cleanup or quarantine ownership]
```

`PciFunction` records segment/bus/device/function, immutable discovery identity,
resources, capability offsets and parent topology. It does not itself confer
access. `IsolationGroup` identifies devices that cannot safely have different
owners. `ResetScope` records additional functions affected by a reset. Do not
merge these concepts into a misleading per-function ownership flag. Peer-to-peer
paths and requester aliases can reduce isolation below the apparent function
boundary; the [VFIO grouping discussion](https://docs.kernel.org/driver-api/vfio.html)
illustrates why topology matters.

`DeviceGrant` owns the group lease, generation, policy, domain, resource charges
and references to its bound process incarnation. Keep the operating descriptor
separate from a supervisor's revoke/status handle. Only the kernel bootstrap
creates manager authority; init can delegate a narrowly scoped ticket. Root UID,
a scoped service name and a signed binary are not substitutes for that authority.

Proposed launch flow:

1. The launcher obtains a catalog entry and requests an inactive group lease.
2. The kernel returns a supervisor handle and a one-use claim ticket.
3. The launcher passes the ticket by deliberate fork/exec inheritance, closing
   unrelated inherited handles. Unclaimed tickets may survive that initial exec.
4. The driver atomically consumes the ticket. The kernel binds the grant to its
   process incarnation and returns an operating FD with mandatory close-on-exec.
5. The driver allocates DMA arenas, binds interrupts and establishes approved
   mapping reservations. `activate` freezes the resource set, installs protection
   and admits bus mastering; MMIO becomes accessible only after that succeeds.

A consumed ticket cannot claim again, including from an inherited copy. Operating
handles may be duplicated inside their owner process, but no SCM_RIGHTS transfer
or cross-process descriptor-table sharing is allowed in v1. This needs explicit
VFS policy; CLOEXEC alone is insufficient. A process with a bound grant or live
device mappings cannot fork a new process: return EBUSY before copying resources.
Claim also rejects an address space or file table already shared with another
process. Process creation and claim serialize this ownership check; reference
counts that include internal pins are not a substitute for process-owner counts.
Normal same-process pthread creation remains supported. At successful exec commit,
invalidate operating authority and remove CPU device mappings before the new image
can run. Hardware retirement may continue asynchronously with retained backing;
failed pre-commit exec preserves the old grant. An unclaimed ticket is the narrow
launch-time exception.

Owner exit starts revocation even when another process retains an old ticket or
status reference. Retained references may inspect final state but cannot keep
hardware active. Last operating-FD close also requests revocation; outstanding
mappings become invalid rather than silently extending device authority. Count
operating descriptor references separately from mapping/backing pins: the final
generic object reference is not the last user-visible close. Manager exit requests
revocation of its leases. Public close/exit can hand cleanup to an
owning kernel worker; quarantined resources remain kernel-owned and charged.

Initial operations should be typed and small: enumerate/query, lease, claim,
allocate DMA, describe/map register region, create IRQ event, activate, query
status and request revoke. Add versioned size/reserved fields and copyout-safe
ownership transfer. Prepare objects and quota first, publish only after all
fallible steps succeed, and unwind unpublished objects on EFAULT. Do not expose
a general arbitrary-config-write or physical-memory-map operation.

## PCI discovery and resource ownership

### Static discovery

Extend the production ACPI parser with separate copied MCFG and DMAR records.
Validate complete table checksums, lengths, revisions, reserved fields as required,
record strides, duplicate scopes, address arithmetic and explicit limits. Preserve
the existing MADT/FADT/HPET path. Include checked IVRS records in discovery work;
both DMAR and IVRS scope resolution must be ready for their D3 backends.

An MCFG allocation describes a config aperture, not a root-resource reservation.
Its base is relative to bus zero even when its valid bus range starts elsewhere.
Root bus ranges and apertures come from namespace resources. These distinctions
are documented in [PCI/ACPI integration](https://www.kernel.org/doc/html/latest/PCI/acpi-info.html).

For a validated ECAM entry, calculate with checked 64-bit arithmetic:

```text
physical = base + (bus << 20) + (device << 15) + (function << 12) + register
```

Require the bus within that allocation, device < 32, function < 8, register within
4096 bytes, legal access width/alignment and a non-overlapping physical resource
claim. Never subtract the allocation's first bus from the specification's base.
Test nonzero starting buses explicitly.

Use width-specific config accessors with ordering and short serialization where
needed. Keep CF8/CFC as an explicitly supported segment-zero diagnostic fallback
for legacy 256-byte config space. It cannot discover PCIe extended capabilities
and cannot alone qualify secure assignment. Serialize the entire address/data
transaction; do not expose the ports to drivers.

Begin with an inventory-only Q35 profile. Enumerate firmware-configured reachable
buses, recognize multifunction devices and bridges, bound capability walks with
visited-offset detection, and detect overlapping/cyclic bus routes. Record PCIe,
MSI/MSI-X, ACS, ARI, ATS, PASID, PRI, SR-IOV and reset-related capabilities without
enabling them. ARI/SR-IOV/alias topologies not yet decoded are diagnostic-only and
make the affected ownership domain ineligible. Unknown hardware is not silently
assumed to be a singleton group.

The read-only pass must not size BARs by writing all ones, enable decoding/BME,
assign bus numbers or reset hardware. Record raw assigned BARs; mark unknown
extents explicitly. A later exclusive acquisition phase can stop a candidate,
disable decoding, save/probe/restore its BARs, correctly handle 64-bit pairs, and
validate complete extents against the resource registry. Avoid wide config RMW
that unintentionally acknowledges write-one-to-clear status bits.

### Firmware roots and takeover

General physical support needs `_HID`/`_CID`, `_SEG`, `_BBN`, `_STA`, `_CRS` and
relevant `_OSC` negotiation. `_PRT` is needed before later PCI INTx support.
The [ACPI device configuration specification](https://uefi.org/specs/ACPI/6.6/)
defines these namespace contracts. Do not infer host windows from the lowest BAR
address or treat every MCFG allocation as a complete root bridge.

I recommend evaluating and pinning [uACPI](https://github.com/uACPI/uACPI), a
MIT-licensed AML implementation, rather than writing a partial AML interpreter.
Retain the small early static-table parser. Run namespace evaluation later in
ordinary kernel thread context with explicit allocation, locking, event and
operation-region adapters. Validate GPR-only compilation and bound interpreter
resources and supported operation regions. Firmware AML becomes part of the
trusted platform path; restricting method selection does not make it untrusted
code safe. Failure to resolve roots/ownership leaves assignment unavailable.

Before that integration, permit an explicit Q35 laboratory root profile with
validated firmware-assigned windows. Label it emulator-specific and never use it
as a fallback for an unknown physical platform. No UEFI boot-services dependency
is introduced; both GRUB boot paths supply ACPI to the same kernel implementation.

A physical resource registry must reject RAM/MMIO/ECAM/firmware/framebuffer/BAR
conflicts and incompatible cache aliases. Represent root/bridge windows as parent
resources so legitimate child BAR containment is distinct from conflicting claims.
If discovery identifies an aperture
already handed to the allocator, reject takeover and repair boot reservation order;
do not reclaim live frames speculatively. Boot display, firmware devices and
future kernel storage retain kernel ownership. No blanket BAR reallocation,
bus renumbering, firmware-device reset or PCI power-management takeover in v1.

## IOMMU architecture

Keep policy in a common layer and hardware sequencing in backend implementations.
A `DmaDomain` has an allowed IOVA space, mapping ledger, charge owner and references
to every translation engine involved. Begin by granting groups covered by one
engine; reject cross-engine groups until atomic multi-engine retirement exists.
Preserve a representation that can later cover them without changing driver ABI.

The internal backend contract should separate preparation, publication and
completion:

```text
probe capabilities and firmware coverage
prepare blocked requester context / domain
install DMA mappings while inactive
attach requesters; synchronize translation visibility
install source-validated interrupt routes
activate only after the common admission transaction succeeds
block requesters; invalidate and drain with bounded completion
report isolation established, resources reclaimable, reset required, or containment failed
```

A backend reports actual capabilities, address widths, supported page sizes,
coherency requirements and invalidation/drain guarantees. Never implement a
required synchronization operation as a successful no-op. Hardware IOMMU presence
is independent of the Zen 3/Tiger Lake CPUID baseline.

### Intel VT-d backend (D3)

Use DMAR scopes to associate PCI requesters and interrupt sources with remapping
units. Interpret explicit scopes, include-all units, reserved ranges and relevant
platform restrictions before activation. The initial supported subset requires
legacy second-level translation, a supported 39- or 48-bit adjusted width, 4-KiB
pages, queued invalidation, interrupt remapping and the completion semantics needed
for retirement. Unknown required features or unresolved requester coverage fail
admission. Scalable-only hardware is a later backend mode, not an excuse to enable
passthrough.

Keep root/context/page/interrupt tables kernel-only, with bounded command and fault
storage. Install blocked/default-deny requester state, including device aliases.
Make cache visibility, context invalidation, IOTLB invalidation and interrupt-entry
cache invalidation explicit. ATS, PRI, PASID, device-TLB caching and shared virtual
addressing remain disabled; no user CR3 is an IOMMU root. Negotiate xAPIC/x2APIC
interrupt formats from actual capabilities.

Cache invalidation and draining outstanding transactions are distinct obligations.
Intel documents capability-dependent drain behavior and completion ordering in
VT-d §6.5.4; the driver must implement and test the relevant sequence, not equate
posting a command with retirement. See the [VT-d architecture specification,
revision 4.0](https://cdrdv2-public.intel.com/671081/vt-directed-io-spec.pdf).

Enabling a remapping unit affects more than the selected device. Build a complete
unit takeover plan first: all active requesters must have a known blocked or
kernel-owned domain, and firmware-required mappings must remain accounted for.
Reject v1 grants involving firmware-reserved DMA regions; never satisfy them with
an unrestricted identity map of RAM. If a physical unit's firmware/display
activity cannot be reconciled, leave that unit unavailable for assignment.
Existing firmware-enabled translation requires a documented takeover path rather
than overwriting unknown tables. A partially completed unit transition must be
verified rolled back or treated as a platform failure.

### AMD-Vi backend (D3)

Implement IVRS coverage, requester aliases, reserved/exclusion ranges, device
tables, I/O page tables, command completion, event/fault handling and interrupt
remapping behind the same common contracts. AMD and Intel command/table layouts
must remain separate. The [kernel's architecture guide](https://docs.kernel.org/arch/x86/iommu.html)
identifies the firmware models and AMD specification 48882; pin an accessible
vendor specification revision before implementing registers.

Require QEMU AMD-Vi functional tests on the N100 in D3, then qualify physical AMD
hardware separately. AMD IOMMU emulation does not establish AMD MWAITX execution,
physical isolation-group correctness or real-device reset behavior. Do not block
Intel discovery work on obtaining the old MWAITX-patched QEMU fork.

## DMA and MMIO contracts

### Dedicated DMA arenas

Allocate a zeroed `DmaObject` with fixed page-aligned length and a pinned frame list.
Give the driver an opaque buffer ID and IOVA, never host physical addresses.
Physical pages may be discontiguous; the IOVA allocator supplies a suitably aligned
range below the selected device's address limit. Distinguish device-read,
device-write and bidirectional permissions. Reject overflow, unaligned ranges,
unsupported directions, MMIO/interrupt apertures and access beyond the object.

Only dedicated DMA objects may enter v1 domains. Ordinary anonymous/shared/COW,
file-backed, executable and shadow-stack pages are ineligible. No arbitrary
`register(user_pointer, length)` API. This intentionally keeps application shared
payload pools separate from the driver's DMA arenas; copying between them is an
acceptable initial boundary.

Prepare and populate all DMA backing before activation. Freeze IOVA mappings and
permissions for the active grant. A CPU `munmap` can remove the caller's view but
must not unpin the arena. Closing a buffer FD drops its CPU-side reference only.
Object resize, transfer, COW and active unregister/reuse are rejected. Process
exit transfers retained device pins and charges to cleanup/quarantine ownership.

Freezing mappings is a security/lifetime simplification, not just a performance
choice. A compromised driver can keep submitting an old numeric IOVA; a software
generation on a new buffer cannot distinguish that transaction. Reuse therefore
requires retirement of the old grant and verified hardware quiescence/reset.
Future dynamic registration needs a separate stale-address and in-flight access
contract.

CPU/device publication barriers remain required even for coherent RAM. Support
only an explicitly qualified coherency/table-maintenance model initially. Buffer
state transitions describe driver protocol ownership; the kernel guarantees the
backing/domain boundary, not honesty of a driver's completion report.

### Register mappings

Derive regions from a kernel-reviewed device policy plus validated BAR resources.
Return region identifiers and allowed access attributes, not arbitrary PFNs.
Initial mappings are UC, NX and owner-bound; add WC only for a reviewed device
requirement. Register mappings must not become futex words, COW pages, executable
ELF backing or ordinary checked-copy RAM aliases.

Page granularity is an authority boundary. Never expose a writable page containing
MSI-X tables or other privileged controls just because the requested byte range
excludes those registers. Either reserve the whole page or use a narrow mediated
register operation with validated offsets, widths and semantics. Config space,
ROM, routing, reset and IOMMU registers are never mapped to the driver.

Add explicit device region/backing kinds to the user VM. Their fault path checks
grant generation and state; revoke marks them dead before removing PTEs and waits
for acknowledged shootdowns. Track every alias. Destruction and revoke use owning
references so a concurrent last-unmap cannot free the region object being revoked.

## Interrupts and concurrency

Generalize the IRQ core to represent MSI and remapped sources independently of
legacy GSIs. Keep privileged routing and EOI in the kernel. Source validation and
blocking of unremapped compatibility traffic are admission requirements; protecting
MSI config registers alone is not the complete isolation proof.

Unit-wide interrupt-remapping activation must also transition existing IOAPIC
sources, including timer and keyboard routes, to the required remapped format.
Resolve their firmware source identities before disabling compatibility traffic;
do not enable a secure MSI path while silently breaking ordinary interrupts.

Provide a pollable IRQ object with a generation, monotonically increasing event
sequence, bounded pending state and explicit arm/ack protocol. The hard path only
records/coalesces and wakes; it neither allocates nor performs reset, IOMMU waits
or user copies. MSI lacks the level-line behavior of the current PIT binding:
coalescing/arming must preserve pending work without assuming identical masking
semantics. Retire handlers and late vectors before reusing routing entries.

Initially keep control operations on the existing BSP controller path. Prepare
sleeping work before entering it; no long spinlock, global device lock or user
mutex may span controller RPCs, TLB shootdowns or IOMMU completion waits. Use
per-group sleeping transition locks, short per-unit queue locks, preallocated
completion/fault records and ordinary kernel cleanup workers. Disjoint groups
must not serialize through one global runtime lock.

Avoid nesting group transition locks with VM topology locks. Revoke publishes its
state under the group lock, pins/snapshots mappings, drops that lock, invalidates
VM aliases, then resumes the hardware transaction after checking its generation.
Map admission enrolls an owned pending mapping before publication. Revocation must
either include that mapping in its retirement set or prevent its PTE publication;
a generation check followed by an unprotected PTE store is insufficient.
Document the final lock graph in code before adding these paths. Hard-fault paths
publish bounded work to cleanup workers and cannot synchronously call into VM.

### Deferred expansion: direct userspace interrupts

The 2026-10-20 discussion identified UINTR as a possible future notification
backend. It is outside D0-D8 and is not a prerequisite for device services.
The planned path remains a bounded kernel IRQ handler that records an event and
wakes the userspace driver when needed; no separate kernel worker is required
for every interrupt. Drivers can batch completions under the ordinary scheduler.

UINTR can deliver a handler within a running Ring 3 thread without kernel entry.
FRED independently changes kernel event entry/return and is not required for that
userspace path. See Intel's [UINTR architecture](https://cdrdv2-public.intel.com/868137/325462-089-sdm-vol-1-2abcd-3abcd-4.pdf)
and [FRED specification](https://cdrdv2-public.intel.com/780121/346446-flexible-return-and-event-delivery.pdf).

Connecting PCIe MSI/MSI-X to UINTR requires a qualified arrangement of I/O
interrupt routing/posting and user-interrupt state. This is not necessarily a new
chipset feature: [SPDK+](https://zhou-diyu.github.io/files/spdkp-hotstorage25.pdf)
demonstrates device-to-userspace delivery using existing hardware. Ordinary VT-d
posted-interrupt descriptors and UINTR descriptors have different layouts and
bookkeeping, so feature presence alone does not establish a usable integration.

A future design must preserve kernel-controlled routing, protected descriptor
state, notification rearming, migration/descheduling, pending-event ownership and
revocation. Prototype delivery is not proof of safe assignment to a compromised
driver. Keep the grant and DMA lifetime contracts independent of notification
delivery, and retain a kernel-mediated fallback. The N100 host directly reported
CPUID.7.0:EDX[5]=0 on 2026-10-20; no Panther Lake platform or direct device UINTR
path was qualified during this discussion.

## Activation, revocation and quarantine

This overview combines group availability with grant progress. The D0 contract
defines the executable grant states; regrant always creates a fresh grant object.

```mermaid
stateDiagram-v2
    [*] --> Available
    Available --> Preparing: exclusive lease
    Preparing --> Activating: freeze setup and install protection
    Activating --> Active: complete admission and enable DMA
    Activating --> Revoking: failure or owner loss
    Preparing --> Retired: reversible rollback and software retirement
    Preparing --> Revoking: published hardware state or owner loss
    Active --> Revoking: close, exit, fault or supervisor revoke
    Revoking --> Retired: containment and drain proven
    Revoking --> Quarantined: completion/reset uncertain
    Retired --> Available: reset scope safe and new generation
    Quarantined --> Available: separately verified recovery
```

Activation requires group ownership, known reset dependencies, a supported
containment path, firmware/resource claims, DMA mappings, register policy,
validated interrupt routes and all quota reservations.
Bus mastering is enabled last. Rollback after a hardware-visible publication uses
the same retirement machinery as revocation; it is not ordinary object destruction.
An explicitly selected laboratory policy may admit a device without proven reset
recovery when containment is supported and its full quarantine budget is reserved.
Such a grant is one-use until separately verified recovery; EDU starts in this class.

Revocation is one generation-scoped transaction:

1. Publish REVOKING; refuse admission, new faults and register/IRQ operations.
2. Revoke CPU submission/control mappings and await CPU TLB acknowledgements.
3. Block interrupt delivery through the kernel-owned mechanism; stop admitting
   hardware submissions and disable bus mastering as supported by the device policy.
4. Invoke the backend/device-specific isolation and drain sequence. Remove access,
   complete required translation/interrupt invalidations and account for already
   accepted transactions. Neither BME clear, reset issuance nor a CPU fence is a
   substitute for that proof. Exact register order belongs in the backend checklist.
5. Retire IRQ handlers and device references. Reclaim backing only after the
   resulting completion certificate says it is safe. Perform reset only within an
   exclusively held reset scope; a replacement grant receives a fresh generation.

If isolation is established but drain/reset is uncertain, quarantine the device
and retain the potentially reachable backing and tables. If isolation itself
cannot be established, quarantine is only an ownership label: use a proven
upstream containment mechanism or stop the platform. Do not claim an IOMMU failure
is safely contained merely because resources are retained.

Quarantine retains per-UID/group/global charges and cannot grow without limit.
When budget is exhausted, reject further grants instead of recycling unsafe pages.
A reset affecting another owner's function is forbidden. Report operational
failure and unknown request outcomes through the existing service protocol;
never reconnect/replay a device operation automatically.

The implemented D5/D6 laboratory policy is deliberately smaller than the original
provisional 64-MiB/eight-arena proposal: two concurrent grants, one 8-KiB arena and
one IRQ each, plus at most 64 retained grant records. IOMMU tables/commands and
fault records have separate fixed bounds. These limits cover the sole manager
scope across every driver UID, including preparing, retiring and quarantined
resources. General configurable per-UID/group budgets belong to expanding the
manager/policy model, not to this fixed two-device fixture.

## Implementation sequence and acceptance gates

| Stage | Deliverable | Gate before proceeding |
| --- | --- | --- |
| D0 | Detailed contracts, checked byte/range helpers and executable lifecycle with simulated publication/completion | Host malformed-input, overflow, rollback, generation and state-transition tests; integration lock/lifetime rules recorded |
| D1 | MCFG/DMAR/IVRS parsing and read-only PCI inventory; config transport and explicit Q35 root profile | BIOS/OVMF discovery matches QMP; no config writes; nonzero bus, bridges, multifunction and malformed capability coverage |
| D2 | Physical resource claims, exclusive BAR probing, root-provider interface and AML integration | Conflicts rejected; save/restore verified; real root resources/ownership resolved before physical assignment |
| D3 | Intel VT-d and AMD-Vi scope resolution, blocked domains and DMA-only kernel tests | Both backends: allowed DMA succeeds; unmapped/wrong-permission/foreign-domain DMA faults and canaries remain intact |
| D4 | MSI and both backends' interrupt remapping, bounded fault/event handling | Source forgery rejected, ordinary timer/keyboard routes still work, overflow/storm tests remain bounded |
| D5 | Grant/ticket, dedicated arenas, revocable user MMIO and userspace EDU service | Owner checks, fork/exec/exit rules, failed-copyout rollback, DMA and IRQ functionality under confinement |
| D6 | Revoke, drain, reset/quarantine and admission accounting | Death during DMA, delayed completion, stale mappings, invalidation timeout, failed reset and exact safe reclamation |
| D7 | Physical Intel and AMD qualification | Both implemented backends pass machine-specific gates; unavailable features explicitly refuse assignment |
| D8 | Select one real NIC and implement its userspace driver | Reviewed register/reset policy and device-specific containment tests before network-stack integration |

D2's Q35 resource work and D3 laboratory bring-up can proceed before general AML
support is complete, but physical assignment cannot bypass D2. D6 will be designed
and unit-tested from D0 onward; the sequence does not postpone thinking about
cleanup until after granting a userspace driver DMA.

Suggested source layout: `kernel/pci/` for config/topology/resources,
`kernel/iommu/` for domain/IOVA policy and Intel/AMD backends, `kernel/device/` for
grants and retirement, and `userspace/services/edu/` for the confined test driver.
Extend existing ACPI, VFS, process, VM and IRQ interfaces rather than introducing
parallel ownership systems. Keep hardware parsers/state helpers testable without
booting the kernel. Preserve the GPR-only audit on production kernel paths.

## Validation profiles and limitations

Use the existing bounded VM runner with new additive device/machine options.
Use the pinned maintained QEMU fork and sequential two-vCPU KVM runs. Initial proposed
Intel options, confirmed against the installed emulator's option list, are:

```text
-machine q35,kernel-irqchip=split
-cpu host,migratable=off -accel kvm -smp 2
-device intel-iommu,intremap=on,eim=on,aw-bits=39,device-iotlb=off
-device edu,dma_mask=0xffffffffffffffff
```

Test 48-bit address width and caching-mode separately. Use the normal GRUB disk
and OVMF runner for UEFI, never direct kernel boot. The required AMD profile uses
`-device amd-iommu,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off` with the
corresponding backend. These are proposed functional profiles, not boot validation
already performed for an unimplemented kernel IOMMU driver. The local
[QEMU options](../qemu/qemu-options.hx) require split/off irqchip for these remapping
profiles; actual `-device ...,help` output takes precedence over stale defaults.

[QEMU EDU](https://www.qemu.org/docs/master/specs/edu.html) supplies MMIO, MSI and
DMA with a configurable address mask. Its local [implementation](../qemu/hw/misc/edu.c)
does not provide a basis for claiming PCIe FLR recovery. Use it to demonstrate
isolation and conservative quarantine; demonstrate successful reset with a separate
qualified device/backend. Never reset the entire VM and count that as driver
restart. Emulated IOMMU tests do not establish physical chipset isolation.

Required coverage includes:

- Corrupt/truncated/overlapping MCFG/DMAR/IVRS records and unresolved scopes.
- Config-width errors, loops, address overflow, 64-bit BAR pairs, conflicting RAM
  or framebuffer apertures, bridge aliases and missing isolation capabilities.
- No-IOMMU and no-interrupt-remapping boots: ordinary operation succeeds, protected
  grants fail explicitly. No forced CPUID or silently unprotected test pass.
- Both DMA directions, permission faults, unmapped IOVAs, two-domain cross-access,
  boundary crossings, canaries, and deliberately selected backing above 4 GiB.
- Mapping visibility before enable, invalidation completion before reuse, command
  queue saturation, fault floods, interrupt storms and bounded cleanup.
- Claim races, stale generations, fd duplication/transfer denial, fork/exec/exit,
  last close versus mapped aliases and copyout failure at every publication step.
- Owner death during pending DMA, failed/unsupported reset, shared reset scopes,
  retained quarantine charges and safe regrant only after retirement proof.
- Existing BIOS/UEFI console, keyboard, PIT, KPTI/CET/PCID and service regressions.
  Include explicit WAITPKG, masked fallback and single-CPU functional coverage;
  use MWAITX on a supporting AMD host when available.

For reclamation, count descriptors, grant/domain/IRQ objects, pinned pages, IOVA
reservations and translation tables at defined quiescent boundaries. Track
permanently retained kernel infrastructure separately and exactly. Do not tolerate
an unexplained page delta or pretend quarantined memory is reclaimed.

## D1 implementation and limits

The production [firmware decoder](../kernel/firmware/io_tables.cpp) is called by
normal ACPI discovery on both boot paths. Each optional table retains at most
16 KiB of copied bytes and 128 indexed top-level records; MCFG allows 32
allocations. Missing tables are normal. Malformed tables, duplicate tables/engine
records, invalid known fields and exhausted limits fail discovery transactionally,
following the existing ACPI error policy. The complete copied table is checksummed;
physical reads remain bounded to 256 bytes and allocate no frames.

MCFG decodes bus-zero-relative bases with checked aperture arithmetic and rejects
physical or same-segment bus overlap. DMAR walks DRHD/RMRR/ATSR/RHSA/ANDD/SATC/SIDP
layouts and bounded device paths. IVRS accepts revisions 1/2, IVHD 10h/11h/40h,
fixed device/alias/range entries, F0h HID entries and IVMD extents. Alternative IVHD
formats for one engine are retained separately. The layouts follow Intel VT-d revision 4.0 and AMD IOMMU revision 3.10
([AMD-authored specification mirror](https://kib.kiev.ua/x86docs/AMD/IOMMU/48882-3.10.pdf)).
IVMD byte extents remain exact;
D3 must check outward page rounding before creating mappings. Unknown delimited
records are retained with `understood=false`. Unknown variable IVHD entry types
have no generic stride: retain the enclosing record, mark it incomplete and stop
walking that record. The flag describes structural decoder coverage, **not**
assignment eligibility. Cross-record requester ownership, scope resolution,
reserved-memory policy, engine selection and register capability checks belong
to D3. No IOMMU registers are mapped or programmed by D1.

The [PCI scanner](../kernel/pci/discovery.cpp) takes explicit roots and a read-only
transport. Its inventory limit is 512 functions and 32 roots, with at most 256
queued buses per root. Only reachable, firmware-configured buses are scanned;
unconfigured bridges remain diagnostic. Bus ranges must descend within their
parent window without sibling overlap or cycles. Width/alignment/range checks
precede every read. Conventional/extended capability walkers track visited
aligned offsets, check known minimum sizes and retain selected capability offsets.
Unknown capabilities and ARI/SR-IOV remain diagnostic; this is not a full capability
payload decoder. Duplicate known IDs clear their usable offset and set an
ambiguity mask. QEMU 11.1.2's AMD IOMMU exposes this case with two MSI
entries; later programming must resolve it explicitly. Raw assigned BAR values
are copied without size probing; their extents remain unknown.

At the D1 checkpoint, `PCI_DISCOVERY=off` was the default. The `ecam` and
`legacy` opt-ins enabled the
[Q35 laboratory adapter](../kernel/pci/q35.cpp) in ordinary kernel thread context
after SMP startup. It checks Q35 host-bridge identity and requires one segment-zero,
bus-0..255, 256-MiB MCFG window in the supported Q35 range. It rejects overlap with
RAM, reclaim/NVS memory, modules and the framebuffer; the existing mapper also
rejects RAM/cache aliases. This is an emulator profile, not physical root/resource
discovery. There is no physical-device assignment or general resource registry.

ECAM holds one supervisor NX/UC function page at a time and releases it before
publishing inventory. Mapping operations hold no spinlock. The synchronous scanner
has one owner; future concurrent callers need explicit transport ownership.
`legacy` uses segment-zero CF8/CFC and the first 256 bytes only. Selector writes
are serialized and restored; there are no writes to device configuration data.
The laboratory profile still requires the checked Q35 MCFG window, even when
selecting this diagnostic transport. Neither path sizes BARs, changes BME,
renumbers buses, resets devices or changes interrupt routing. Inventory is kernel
metadata and serial diagnostics, with no new syscall or userspace grant API.

Run the profiles sequentially:

```sh
make -j2 test-pci
make -j2 test-pci-discovery
make -j2 test-pci-discovery-uefi
make -j2 test-pci-legacy
```

The BIOS/OVMF runner uses two KVM vCPUs, production configuration
(`SELF_TESTS=0 SCHED_DEBUG=0`), a nested bridge and multifunction root ports. It
compares every BDF/vendor/device against QMP, checks expected MCFG/DMAR/IVRS
presence and requires userspace/keytest startup. It runs no-IOMMU, Intel VT-d and
AMD-Vi profiles, with private temporary OVMF variables and bounded process cleanup.
Results live under `build/pci-test/results`; CF8 results use
`build/pci-legacy-test/results`. These establish discovery, not functioning DMA
or interrupt isolation. ASan/UBSan host tests cover parser truncation/checksums,
address overflow, nonzero MCFG buses/segments, alternate AMD records, duplicate
scopes/engines, capability cycles, bridge conflicts and inventory limits. Root
ACPI tests cover optional-table dispatch and rollback.

Validation on the N100 (2026-10-20): the six BIOS/OVMF ECAM profiles matched
QMP (10 functions without/with Intel IOMMU, 11 with AMD), and BIOS CF8 matched all
10 functions. The full host suite and production GPR audit passed. The service
suite passed AUTO, required WAITPKG and AUTO with `waitpkg=off`, on two vCPUs.
Required WAITPKG reported 1,941 worker and 226 dispatcher hardware attempts with
zero PAUSE fallback; the masked run reported zero hardware attempts. These are
functional coverage counters, not performance comparisons. A production OVMF
boot with 5 GiB RAM and the UEFI PS/2/framebuffer regression also passed with
discovery disabled. Logs are under
`build/device-d1` and the inventory result directories above.

The following sections record D2 resource claims, BAR save/restore and root-provider
integration. DMA and userspace activation remain gated until their later stages.

## D2 AML discovery foundation (2026-10-21)

The initial `ACPI_NAMESPACE=1` discovery foundation uses a pinned, vendored
[uACPI 7.0.0](../third_party/uacpi/README.tunix.md) interpreter and resource decoder;
its default was zero at this checkpoint (general discovery now enables it).
There is no hand-written AML parser. Upstream files are
unchanged, and ordinary builds need no network access. C objects use freestanding,
GPR-only production flags and participate in the instruction audit.

One ordinary kernel thread loads DSDT/SSDT, walks device identities through
`_HID`/`_CID`, checks root `_STA`, evaluates `_SEG`/`_BBN` and decodes `_CRS`.
Missing `_SEG`/`_BBN` default to zero. Evaluation errors, malformed resources,
unsupported descriptor semantics, conflicting root bus ranges and exhausted
limits reject the entire snapshot. Errors are not silently treated as an absent
root. The snapshot holds at most 32 roots, 64 windows per root and 127-character
paths. It preserves memory write/cache/range attributes and distinguishes producer
windows from consumer extents. Fixed, positive-decode, untranslated address
resources are accepted; unsupported translations, dynamic allocation constraints
and other descriptor types fail explicitly. Root `_STA` is diagnostic evidence,
not initialization or ownership proof.

The Q35 laboratory scanner uses the matching AML root when namespace discovery
is enabled. Its existing single-aperture restrictions remain; this does not yet
make it a general physical PCI transport. Extra roots in the AML snapshot are
not implicitly scanned through that laboratory transport.

This first profile deliberately has **no operation-region access**. The build
omits upstream `default_handlers.c` and supplies one pinned internal hook that
installs rejecting handlers. Attempts to read or write SystemMemory, SystemIO,
PCIConfig or TableData fail before accessing hardware. Other unsupported spaces
have no handler. Table maps are bounded private copies, never live writable
firmware aliases. A 20-byte legacy Multiboot RSDP receives a zero-padded 36-byte
view for uACPI without reading outside the boot tag. Runtime firmware copying
uses the existing serialized VM scratch/shootdown path in ordinary thread context.

The reduced-hardware compile option excludes ACPI event/power/global-lock code;
it does not describe the actual platform. No `_INI` pass, ACPI-mode transition,
`_OSC` negotiation, SCI/Notify installation, or hardware initialization occurs.
Methods depending on hardware access or prior initialization are not yet supported.
Interpreter state is reset after copying results, and zero retained interpreter
bytes/maps are required before publication. This is a discovery experiment and
foundation for physical ACPI support, not completed physical qualification or a
firmware sandbox. The dependency README records allocation and execution bounds.

The new [resource registry](../kernel/device/resources.cpp) is a separate pure
control-plane helper. Caller-owned nodes represent disjoint siblings under explicit
containing windows. Physical memory and I/O namespaces are global; bus namespaces
are segmented. Claims reject overlaps, invalid bounds and stale generations.
A parent cannot be released while it has children. Callers must serialize access
and retain node storage while tokens exist. No allocations or hardware operations
occur under its index operations; its linear sibling scans are outside runtime
I/O paths. The Q35 adapter below now connects it to boot resources and BARs;
device grants remain a later stage.

Targeted checks:

```sh
make -j2 test-acpi-resources test-device-resources
make -j2 test-acpi-namespace
make -j2 test-acpi-namespace-uefi
```

The namespace targets run sequential two-vCPU KVM guests. They require AML root
and interpreter-cleanup evidence, compare PCI inventory with QMP under no/Intel/AMD
IOMMU firmware, and inject SSDTs exercising executable methods, a nonzero segment
and bus range, a memory window above 4 GiB, absent roots, malformed/truncated
resources, translations, overlapping roots, invalid identity/status types, and
operation-region reads/writes during both loading and method evaluation. Negative
cases must reject discovery without publishing roots and release interpreter state.
The fixture emitter constructs test inputs; uACPI performs production decoding.

At the safe stopping checkpoint, targeted ASan/UBSan resource tests, BIOS/EFI
production image builds and the C/C++ GPR audit passed. All 26 final BIOS/OVMF
firmware and injected-AML cases passed. Their results are retained under `build/device-d2/results`, with the build
and validation summaries in `build/device-d2/checkpoint-*.log`. These are functional
checks, not performance evidence.

## D2 laboratory acquisition validated (2026-10-22)

`PCI_RESOURCES=1` requires `ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam`. The default
remains off. The Q35 adapter imports root producer/consumer resources, bridge bus,
I/O, memory and prefetch windows, RAM, low firmware/kernel memory, framebuffer,
APIC/HPET and ECAM exclusions into the registry before probing selected devices.
It merges overlapping kernel exclusions and partitions them under root windows.
The catalog is bounded to 2048 nodes, 512 merged exclusions and eight acquisitions;
exhaustion refuses acquisition. Claims remain held if a hardware result is uncertain.

Only the explicit EDU and pci-testdev fixtures receive configuration writes.
EDU's known 1-MiB BAR is claimed first, then its identity, DMA/factorial/IRQ state
and disabled MSI are checked through a temporary UC mapping. The no-DMA pci-testdev
needs no engine drain. This explicit QEMU handoff allows BME to be cleared even
when OVMF left it enabled; clearing BME alone is never the quiescence proof.
The private writer permits only 16-bit command writes with BME off and 32-bit BAR
writes. Status W1C bits are untouched. Ordinary inventory and CF8 remain read-only.

The production BAR helper saves command and all six BAR words before publication,
disables decoding with readback, sizes 32-bit memory, I/O and paired 64-bit BARs,
then restores and verifies all saved words. Decoding stays disabled until all
resource claims succeed. Malformed masks, unassigned/unaligned ranges, unsupported
BAR types and inaccessible registers reject the acquisition. Failure paths restore
what they can and retain ownership on uncertainty; no failed operation implies a
safe release. ROM sizing and arbitrary PCI configuration access are not provided.
The handling was checked against the PCI discovery practices in
[Linux probe.c](https://github.com/torvalds/linux/blob/master/drivers/pci/probe.c)
and the [QEMU EDU register contract](https://www.qemu.org/docs/master/specs/edu.html).

```sh
make -j2 test-pci-resources
make -j2 test-pci-acquisition
make -j2 test-pci-acquisition-uefi
```

Both acquisition targets passed their no/Intel/AMD firmware matrices on sequential
two-vCPU KVM guests. QMP agrees with all four fixture BAR extents, including an
8-GiB 64-bit BAR above 4 GiB. Guest checks reject RAM, ECAM, display and duplicate
BAR conflicts. Sanitizer tests inject every read/write failure of a successful
probe, including errors reported after a write took effect. Full host tests,
production BIOS/EFI builds, GPR audit and default-off CF8 regression passed.
The earlier 26 namespace cases remain valid; the interpreter was unchanged.
Service execution with namespace discovery passed AUTO, WAITPKG and masked AUTO
fallback. Required WAITPKG recorded 2125 worker and 215 dispatcher hardware
attempts with zero PAUSE attempts after common-TSC/CPL3 qualification. These are
functional checks, not measurements of comparative performance. Logs are under
`build/device-d2`, including `resource-bios.log`, `resource-uefi.log`,
`full-host.log`, `legacy-regression.log` and `service-{auto,waitpkg,fallback}.log`.
Raw acquisition evidence is under `build/device-d2/resource-results`.

This completes the Q35 laboratory D2 path permitted by the stage sequencing
exception above. It does **not** authorize physical assignment: general AML
initialization/operation regions, platform handoff and full physical resource
ownership still require implementation and machine qualification. In particular,
unprobed firmware/kernel-owned BARs are not inferred safe from their base address;
Q35's fixed exclusion policy is not a physical-platform policy. Other devices
remain owned by firmware/kernel. No DMA translation, IRQ activation or userspace
device authority was added here. Real ACPI is intended; AHCI/storage comes later.

A subsequent D3 bring-up check exposed a boot-continuation interrupt issue shared
with namespace discovery: a sleeping worker could not receive its timer wakeup
while the boot loop kept IF clear. The discovery wait now explicitly enables
interrupts and restores the caller's IF afterward. Every injected `_BBN` method
now executes `Sleep(1)` before returning, exercising a real timer park/wake.
All 26 BIOS/OVMF inventory and injected-AML cases passed again with this fix;
see `build/device-d2/aml-sleep-{bios,uefi}.log`.

## Historical D3 checkpoint: emulator fault reporting (2026-10-22)

At this checkpoint D3 was **not complete**. The worktree contained an opt-in `IOMMU_LAB=1` prototype
requiring the D2 ECAM/resource/namespace profile. D4-D6 have not begun. This
checkpoint does not authorize user or physical device assignment. Default builds
leave the IOMMU experiment disabled, and the vanilla QEMU checkout remains at
`4fc49f46dc` without local changes.

The prototype resolves Intel DRHD endpoint/subhierarchy paths and include-all
fallbacks, and AMD IVHD select/range/alias entries with matching legacy/extended
alternatives. It derives conventional-bridge requester aliases from the actual
inventory and PCIe bridge type. Ambiguous coverage, unsupported firmware,
reserved-memory requirements and inconsistent topology reject authority.
`test-iommu-scope` runs the production resolver under ASan/UBSan. This is not yet
a complete physical isolation-group/ACS policy.

The initial control plane has one boot-owned remapping unit, at most eight
non-reused domains and a 2-MiB IOVA aperture per domain, using 4-KiB pages and
39-bit walks. Intel uses legacy root/context tables and queued invalidation;
AMD uses a full device table, command ring and event ring. AMD blocked entries
point to an empty paging root, not a mode-zero bypass. Before BME is admitted,
the laboratory handoff verifies EDU idle state and that QEMU's ICH9 AHCI has no
active/queued commands, rejects unknown devices and disables other bus masters.
All tables, test backing and mappings remain boot-owned even on failure; this is
not the general D6 reclamation implementation. Commands use bounded completion
waits, and a failed completion/overflow refuses further authority.

`tools/iommu_test.py` uses two separate PCIe-to-PCI bridges, each with one EDU,
so source IDs are `0x0200` and `0x0400`. Both firmware profiles use two KVM vCPUs
and preserve serial/QEMU logs and exact launch commands. AMD requires QEMU's
explicit `dma-remap=on`; its default does not exercise DMA translation despite
advertising the firmware/capability interface. No instruction or hardware
capability is faked.

Intel BIOS and OVMF runs passed: allowed bidirectional DMA, a read/write-to-read-only
permission change followed by invalidation, unmapped and foreign-domain writes,
withdrawn-mapping writes, source/address fault attribution and unchanged canaries.
Both then reached userspace/keyboard startup. Host scope tests and production
C/C++ GPR audits passed. This is functional emulator evidence, not physical VT-d
qualification or performance data.

AMD BIOS and OVMF runs passed queued completion and allowed bidirectional DMA,
then rejected the deliberately invalid event evidence. A **one-byte write from
requester `0x0200` to unmapped IOVA `0x4000`** returned:

```text
iommu: AMD-Vi event low=0x200a000000000000 high=0x0
iommu: fault source=0x0 expected=0x200 address=0x0 reason=2
```

The retained QEMU source explains both corrupt fields:

- `amdvi_page_walk()` calls `amdvi_page_fault()` with `as->devfn`, omitting the
  bus byte used for the actual device-table lookup.
- `amdvi_setevent_bits()` calculates its mask from the absolute bit offset.
  Encoding the address uses offset 64, causing `MAKE_64BIT_MASK(64, 64)` to shift
  a 64-bit value by 64 instead of using the offset within the selected word.
- The same fault path also unconditionally marks the event as an interrupt;
  event flag encoding, cached-permission fault reporting and overflow handling
  require review before D4's fault/storm gates can be trusted.

AMD's published IOMMU specification, revision 3.10, section 2.5.2/Table 57,
requires the device ID that caused the lookup and the faulting address. Copies
of that primary specification remain in `build/device-d1/amd-iommu-3.10.{pdf,txt}`.
The emulator's source is `qemu/hw/i386/amd_iommu.c` (event encoding near lines
322-357, page-walk fault near line 1933). Tunix must not substitute the expected
requester or address for corrupt event fields, nor treat a bus-zero-only test as
qualification of downstream requester attribution.

Raw evidence is under `build/device-d3/results`, with image/source hashes in
`build/device-d3/evidence.json`. Reproduction after building the opt-in image:

```sh
make -j2 disk disk-uefi check-gpr BUILD_DIR=build/device-d3 \
  ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 \
  SELF_TESTS=0 SCHED_DEBUG=0 BASH=0
python3 tools/iommu_test.py --vendor amd --disk build/device-d3/images/tunix.img \
  --output build/device-d3/results
python3 tools/iommu_test.py --vendor amd --uefi \
  --disk build/device-d3/images/tunix-uefi.img --output build/device-d3/results
```

The original both-vendor `test-iommu` and `test-iommu-uefi` profiles failed on this QEMU revision;
they are not part of default `make test`. The latter includes only the pure
resolver test. Next work requires an emulator fault-reporting fix in a separately
reviewed qualification build, or a suitable alternate validation platform, while
preserving the requested vanilla checkout. Then finish D3 scope/lifetime review,
negative publication/completion tests and both-vendor qualification before
committing D3 and proceeding to interrupt remapping, userspace grants and retirement.

At the stopping checkpoint, full `make -j2 test` also passed. With
`ACPI_NAMESPACE=1` and the IOMMU experiment disabled, service execution passed
AUTO, required WAITPKG and masked AUTO fallback on two vCPUs. Required WAITPKG
qualified usable mask `0x2` and recorded 1917 worker/328 dispatcher hardware
attempts with zero PAUSE attempts; masked fallback recorded zero hardware
attempts. See `build/device-d3/{host-tests,service-auto,service-waitpkg,service-fallback}.log`.
These regressions protect the existing architecture; they do not substitute for
the failed AMD DMA qualification. The D3 sources remained uncommitted at that checkpoint. The subsequent authorized
VT-d-only completion is recorded below.

## D3 VT-d laboratory completion; AMD deferred (2026-10-22)

The user explicitly approved continuing D3-D6 with only VT-d tested and finishing
AMD-Vi on a different system. Both vendors remain the architectural objective;
AMD completion and the AMD D4 interrupt-remapping path are deferred, not accepted by proxy.
The N100 provides no physical AMD-Vi qualification. The QEMU fault encoder issues
above are independent of the host CPU and must still be addressed for future
emulator qualification. The vanilla checkout is unchanged.

`test-iommu` and `test-iommu-uefi` now select Intel by default;
`IOMMU_TEST_VENDOR=amd` retains the failing AMD reproducer explicitly. The final
VT-d BIOS and OVMF profiles passed real DMA attempts before attachment and after
requester blocking as well as the mapping, permissions, foreign-domain and
withdrawal tests. A separate two-vCPU BIOS guest with 5 GiB RAM passed with all
three test backing pages above 4 GiB. Logs are under `build/device-d3/vtd-results`
and `build/device-d3/vtd-high-results`; the build/GPR/sanitizer summary is
`build/device-d3/vtd-build.log`. These tests are sequential functional coverage.

D3 completes the bounded kernel-owned VT-d laboratory milestone; user grants,
interrupt remapping and general reclamation remain D4-D6. No general physical
assignment, firmware bypass mappings, ATS/PRI/PASID, dynamic IOVA reuse or domain
reuse is authorized. The fixed Q35 register apertures are checked before mapping.
Published allocations remain held on failure. Queue completion waits are bounded,
and any uncertain engine closes further admission. D0's failure/lifecycle tests
remain applicable; hardware timeout/quarantine injection belongs to D6.


## Historical D4 checkpoint: VT-d compatibility interrupt bypass (2026-10-22)

D3 is committed as `63d56bc`. AMD-Vi remains explicitly deferred by user direction.
D4 is **not complete**. The uncommitted prototype is isolated behind
`IOMMU_INTERRUPT_LAB=1`, which requires the existing `IOMMU_LAB=1` D2/D3 profile.
The normal DMA targets retain D3 coverage; `test-iommu-interrupts` and
`test-iommu-interrupts-uefi` are strict D4 gates and currently **fail** on the
unchanged vanilla QEMU v11.1.2 checkout. D5/D6 have not begun.

The prototype installs a VT-d interrupt table with exact requester-ID validation
and queued interrupt-entry-cache invalidation/completion. The single Q35 IOAPIC
source is resolved independently from its DMAR enumeration ID. Before enabling
remapping, every IOAPIC pin must be masked, with no outstanding level delivery,
live route, or global NMI source. PCI MSI configuration stays kernel-owned; INTx
is independently disabled. MSI delivery masks its source and publishes a bounded,
coalesced sequence. Sequence exhaustion is terminal; stale acknowledgements cannot
consume newer publications. This is still laboratory infrastructure, not a public
IRQ-event descriptor or fault worker.

The trusted IOAPIC uses an immutable bank for each online CPU, external kernel
vector and trigger mode. This avoids sleeping or invalidation inside existing
IRQ route creation/migration transactions. On two CPUs the whole interrupt table
is 16 KiB, including 64 separately managed PCI entries. Only the IOAPIC's exact
source ID can use its bank. More than one IOAPIC, non-direct firmware scope paths,
CPU hotplug and destinations above 255 are unsupported in this initial adapter.
Published tables/configuration mappings and retired vector reservations remain
boot-owned. General recycling and runtime control concurrency are not implemented.

BIOS and OVMF two-vCPU runs both verified actual MSI delivery, rejection of A's
attempt to use B's IRTE (fault reason `0x26`), bounded coalescing of 1024 masked
notifications, sticky-status recheck on rearm, and HPET level delivery/EOI/rearm
with IOAPIC migration between CPUs. They then failed the compatibility-format
test with this retained evidence:

```
iommu: interrupt status GSTS=0xc7000000 IRTA=...
iommu: MSI requester rejection/coalescing and remapped IOAPIC migration passed
iommu: UNSAFE compatibility MSI bypass delivered=3 expected=2; bus masters disabled
[panic] iommu: laboratory isolation failed; hardware/backing retained
```

GSTS.IRES is set and GSTS.CFIS is clear. The test supplies a compatibility-format
MSI targeting only its own harmless test vector, with a valid vector in MSI data.
An extra handler delivery proves bypass; this is not merely missing fault
reporting. Both EDU sources have MSI and bus mastering disabled before the test
returns failure, and their DMA contexts were already blocked. No backing is freed.
Logs, QEMU traces and exact commands are retained in `build/device-d4/results`.

Intel VT-d revision 4.0 section 5.1.4 requires compatibility-format requests to be
blocked when CFIS is clear (and also when IRTA.EIME is set). Section 11's GCMD/GSTS
register definitions confirm CFI/CFIS bit 23. The local primary reference is
`build/device-proposal/vtd.pdf` from
<https://cdrdv2-public.intel.com/671081/vt-directed-io-spec.pdf>.
In this QEMU checkout, `hw/i386/intel_iommu.c:vtd_interrupt_remap_msi()` instead
copies every compatibility-format message directly to its output when
`int_mode != VTD_IR_INT_FORMAT_REMAP`, without consulting CFIS or EIME. Its GCMD
handler also does not implement CFI state transitions. Changing guest destination
mode, interrupt-table entries, DMA PTEs or KVM IRQ-chip mode cannot close that
unconditional bypass. The QEMU source remains unchanged as requested.

The next step requires a corrected emulator implementation or physical VT-d
qualification before claiming hostile-driver interrupt isolation. Keep this test
failing rather than treating ordinary remapped MSI delivery as full qualification.
On a corrected platform, finish compatibility rejection, post-remapping keyboard
injection and fault-overflow containment, then review D4 lifetime/control paths and
commit D4. Only then continue to D5 userspace grants and D6 retirement/quarantine.
The keyboard check is implemented in the runner but has not been reached here.

Checkpoint regression results: full `make -j2 test`, production GPR audit and
format/diff checks passed. With `IOMMU_INTERRUPT_LAB=0`, the D3 BIOS and OVMF DMA
profiles both passed again (`build/device-d4/d3-regression`). Service execution
with ACPI discovery enabled passed AUTO, required WAITPKG and WAITPKG-masked AUTO
in sequential two-vCPU VMs. The required WAITPKG sample recorded usable mask
`0x2`, 2007 worker hardware attempts, 177 dispatcher hardware attempts and zero
PAUSE fallbacks. These are functional checks without a performance claim. Logs
are `build/device-d4/{host-tests,service-auto,service-waitpkg,service-fallback}.log`.
D4 BIOS/OVMF security gates remain failures; ordinary regression success does not
qualify the compatibility-interrupt bypass.


## Maintained QEMU fork and D4 continuation (2026-10-22)

The user superseded the vanilla-only requirement and prepared the
`tunix_dev_patches` branch from v11.1.2. Fork commit `479c008406` implements
GCMD.CFI/GSTS.CFIS state and rejects compatibility MSI with reason `0x25` when
CFIS is clear or EIME is set. The existing CSR migration state contains CFIS;
no new migration fields were added. The accompanying independent QTest sends
real PCI EDU MSI writes and checks IR-disabled passthrough, CFI toggling, EIME's
override, valid remapped messages, requester mismatch, fault attribution and reset.
QTest and tunix's BIOS/OVMF real MSI and post-remapping keyboard checks passed.
The historical bypass reproducer remains a strict regression gate. No kernel
expectation was relaxed to accept the emulator's former behavior.

Fresh clones use the published fork commit recorded by the superproject. Preserve
patches and tests in the fork; publish fork commits before pinning them here.
MWAITX passthrough will be reimplemented separately, with AMD execution coverage.


## D4 VT-d laboratory completion (2026-10-22)

With published QEMU fork commit `479c008406`, the strict BIOS and OVMF interrupt
profiles now pass real MSI delivery, wrong-requester rejection, compatibility
blocking (fault `0x25`), coalescing/rearm, HPET level IRQ/EOI, CPU migration and
QMP-injected keyboard input after userspace startup. `test-iommu-overflow` and its
OVMF counterpart inject faults from two distinct requesters without consuming the
first record, observe FSTS `0x3`, disable both EDU bus masters, poison further
engine admission and retain all published backing before the intentional panic.
This is bounded fail-stop handling; recoverable production fault service and
per-grant quarantine belong to the next lifecycle adapters. No unknown overflow
is treated as complete attribution or permission to reclaim.

QEMU QTest, scope/event ASan/UBSan host tests, and the production GPR audit pass.
Evidence is retained under `build/device-d4` (QEMU build/QTest and final BIOS/OVMF
logs), `build/iommu-interrupts/results` and `build/iommu-overflow/results`.
All guest runs used two vCPUs sequentially. The D4 implementation retains the
single externally serialized control owner, immutable trusted IOAPIC bank and
boot-owned table/vector storage described above. AMD's remapper and physical
qualification remain deferred. D5 adds userspace lifetime and runtime ownership;
this stage alone grants no userspace MMIO, config or DMA authority.

## D5 userspace adapter (2026-10-22)

`IOMMU_USER_LAB=1` requires the D4 Intel laboratory profile and remains disabled
by default. It hands init descriptor 3, a one-use bootstrap ticket for a manager
scoped to the two already-qualified EDU requesters. It exposes no pathname, raw
physical mapping, arbitrary PCI configuration, or physical-platform assignment.
AMD-Vi and physical qualification remain deferred.

The fixed-width version-1 protocol is in `include/tunix/device.h`. All input fields
not used by an operation must be zero. Bootstrap MANAGER publishes an
incarnation/image-bound manager; LEASE selects opaque laboratory ID 0 or 1 and
returns supervisor and one-use ticket descriptors. CLAIM binds a private process
space/table and publishes an operating descriptor. PREPARE publishes DMA/IRQ
handles and inaccessible MMIO/arena VAs, plus an 8-KiB arena at IOVA 0x1000.
ACTIVATE returns only syscall status. STATUS snapshots phase, generation, event
sequence and retained arena bytes. REVOKE closes admission and queues cleanup;
ARM accepts the observed IRQ sequence after the driver clears device status.
The bootstrap ticket's STATUS reports retained grant-record count in `argument`,
charged arena bytes in `bytes`, and consumed runtime fault-record count in
`sequence`. Grant STATUS uses `argument` for a stable reason enum.
The prototype deliberately has no general catalog pagination or dynamic manifest.

Every device has one 4-KiB reviewed MMIO page, two dedicated zeroed coherent RAM
pages, one MSI event and one exclusive domain generation. Two device leases and
64 retained grant records bound admission, including inert FD-held generations.
No new arena enters an active domain. The default no-grant boot remains unchanged.
The full BAR is not mapped: only its first register page is exposed. Kernel
checked copies, futex access, protection changes, generic unmap and COW cannot
operate on these special regions. PTEs borrow backing owned independently by the
grant; revocation removes every alias and acknowledges shootdowns before release.

The short catalog lock serializes ownership and FD commit. A separate sleeping
per-grant transaction mutex serializes ordinary control calls and cleanup; IRQ
publication and the nonblocking revocation latch do not take it. This initial
bounded adapter intentionally serializes control transactions, not queue I/O.
It is not the short state lock described in D0: it may span VM work/copyout and
bounded hardware waits, while catalog, descriptor and IRQ state locks never do.
A per-unit controller mutex serializes VT-d submissions. No locks are held while
waiting for exec's CPU-detachment condition. Setup, activation, CPU publication
and retirement retain D0 Pending enrollment until their operations settle.

Descriptor reservation/copyout precedes atomic publication under catalog -> file
table ordering. Final-slot removal closes admission before dropping the table
lock; callbacks queue cleanup afterward. Operation pins cannot resurrect a closed
handle. Operating/DMA/IRQ descriptors enforce CLOEXEC even through dup/fcntl;
all device handles reject SCM_RIGHTS. Explicit process-owner counts distinguish
CLONE_VM/FILES sharing from internal pins. Fork is rejected while CPU ownership
remains; same-process workers are supported. Failed exec preserves authority;
successful exec detaches old CPU mappings before publishing the new image.
Cleanup transfers space/process pins away from dying owners and drops them after
CPU retirement, independently of hardware drain.

The IRQ handler disables MSI, coalesces a bounded event and wakes pollers. ARM
rechecks sticky status after enabling MSI. Unit faults mask their interrupt and
wake the ordinary BSP worker; the worker attributes records before retiring or
reusing a requester. Overflow or uncertain invalidation stops the laboratory
platform with backing retained. The basic cleanup waits for EDU idle, wipes its
entire internal 4-KiB DMA buffer, blocks/drains the domain, removes the IRTE and
retires pending APIC delivery. EDU has no qualified FLR; idle/sanitize is its
reviewed normal-reuse procedure. A busy device remains quarantined with its arena
and exclusive lease retained. D6 qualifies adversarial retirement below.

`/bin/edu-driver` is a native userspace qualification service. Its single hardware
queue runs behind one ordinary worker in the existing authenticated copied/shared
service runtime. The runtime's optional transform callback executes outside its
locks and must settle any asynchronous operation before returning. The driver
uses direct register/arena access for submission, IRQ descriptor polling for
completion. Invalid unsubmitted requests can return FAILED; uncertain hardware
completion revokes and terminates the service so clients retain UNKNOWN outcomes
without replay. A worker never reuses its command arena while completion is
uncertain.
The launcher tests both copied and shared request/reply paths under capability
confinement. Bootstrap authority is discarded before normal keytest startup.

Validation commands (sequential, two KVM vCPUs):

```
make -j2 test-device-userspace
make -j2 test-device-userspace-uefi
make -j2 test-service-execution ACPI_NAMESPACE=1 SERVICE_TEST_WAIT=waitpkg
```

The device tests require actual DMA/IRQ service replies, one-use tickets,
failed CLAIM/PREPARE copyout rollback, private CLONE_VM/FILES ownership,
mandatory CLOEXEC, no post-claim fork, zero arenas, generic-copy rejection,
owner-loss retirement and zero retained grant records. They also retain D3/D4
isolation tests and QMP-injected keyboard delivery. They are functional emulator
checks, not physical hardware or performance evidence.

D5 validation passed on the N100: BIOS and OVMF device/service runs, full host
`make -j2 test`, GPR audit (99 production units in the device profile), and
service execution with required WAITPKG, AUTO, and masked WAITPKG/MONITOR fallback.
The required WAITPKG run recorded 2,012 worker hardware attempts and zero PAUSE
fallback. Evidence is under `build/device-user/results` and
`build/device-d4/d5-{bios,uefi,host,waitpkg,auto,fallback}.log`. Broader retirement
injection and exact retained-resource accounting were subsequently qualified in D6 below.

## D6 retirement qualification (2026-10-22)

D6 is complete for the Intel/Q35 laboratory scope. It does **not** qualify a
physical reset sequence, AMD-Vi, arbitrary devices, or recovery from quarantine.
EDU has no qualified FLR: its normal reuse certificate requires idle state and
sanitizing its whole internal DMA buffer. If the device remains busy beyond the
bounded drain deadline, reset/reuse is unproven and the lease stays QUARANTINED
until reboot. No unsafe reset or early page recycling is substituted.

The runtime now records the first revoke cause (explicit, final operating/ticket
slot, owner loss or attributed fault), with BUSY identifying failed device reuse.
Bootstrap STATUS independently accounts for arena bytes, retained grant metadata,
and runtime fault records. Arena charge follows actual contiguous-page allocation
and successful release; it survives FD close, driver exit, manager exit and zombie
collection. Retired FD-held grants keep metadata charge but no DMA charge. The
64-record ceiling returns ENOSPC; an occupied/quarantined requester returns EBUSY.
No process/space pin is retained solely to keep quarantined DMA pages alive.

The maintained QEMU branch adds documented, host-only diagnostic properties
([fork notes](../qemu/README.tunix.md)). Defaults preserve normal behavior. QTest
checks stalled/resumed invalidation completion, delayed EDU DMA contents, and a
late callback denied after bus-master removal. Guest tests set these properties
through QMP only after the target grant is active; every run retains readback.
The guest cannot enable the fixtures through its MMIO or descriptor ABI.

`IOMMU_RETIRE_TEST=1` requires the D5 profile and adds these gates:

| Case | Required evidence |
| --- | --- |
| Explicit revoke and repeated revoke | Terminal state, zero arena bytes, fork permitted after CPU detachment |
| Final operating slot via dup2 replacement | Earlier dup/arena-handle close preserves ACTIVE; final slot triggers retirement |
| Device descriptor transfer | SCM_RIGHTS rejects the operating handle |
| Owner death during DMA | RUN is observed before exit; cleanup drains and retires the generation |
| Unmapped IOVA | Real VT-d fault revokes the correctly attributed owner |
| Stale MMIO and arena addresses | Separate children receive SIGSEGV after retirement |
| Exec | Failed lookup preserves usable DMA; successful exec closes operating FD and removes CPU authority |
| Retained metadata | 64 distinct retired generations exhaust admission; closing their status handles restores exact zero charge |
| Delayed DMA / failed reuse | Five-second EDU DMA exceeds the two-second drain bound; requester stays quarantined and new lease is refused |
| Late callback after quarantine | QEMU reports exactly one additional completed callback and one rejected PCI DMA transaction; 8192 bytes stay retained |
| Manager death | A still-living independent driver loses its grant and retires; the other quarantined device stays charged |
| Queued-invalidation timeout | Accepted real descriptors do not complete; the kernel closes admission, disables both bus masters, keeps 8192 bytes and pending enrollment, sends fatal NMIs to peers and halts the BSP |

A late EDU callback is normally blocked by disabled PCI bus mastering **before**
it reaches VT-d. Therefore that test checks actual callback/PCI failure counters,
not an invented IOMMU fault. D3 independently proves blocked contexts reject DMA
with BME still enabled. The quarantine run also proves the unrelated device can
activate and retire without clearing or resetting the quarantined function.

The timeout is an intentional failed boot. The runner requires the programmed
stall/readback, exact retained-byte diagnostic, containment marker and peer fatal
NMI entry, and rejects
normal keytest startup. The guest never treats a timed-out hardware write as
cancelled. Fault overflow remains covered by D4's separate fail-stop profiles.

Run these sequentially, with the runner's fixed two KVM vCPUs:

```
make -j2 test-device-retirement
make -j2 test-device-retirement-uefi
make -j2 test-device-invalidation-timeout
make -j2 test-device-invalidation-timeout-uefi
```

BIOS and OVMF passed both the quarantine and timeout profiles on the N100.
Artifacts are in `build/device-retirement/results`, including command JSON,
serial, QEMU diagnostics, injection readback, and late-DMA counters. QTest evidence
is in `build/device-d6/qemu-final-qtest.log`. These are functional emulator results;
physical Intel/AMD qualification remains D7, followed by a reviewed real NIC in D8.

D6's final regression set also passed full host `make -j2 test`, production GPR
audit, required WAITPKG service execution (1,953 worker hardware attempts, zero
PAUSE fallback), AUTO, and masked WAITPKG/MONITOR fallback. The ordinary D5 BIOS
service profile passed again after the uncertain-completion driver fix. Logs are
in `build/device-d6/{host,waitpkg,auto,fallback,device-user-final}.log`. The
maintained QEMU commits are `479c008406` (CFI/CFIS correction) and `aaa2cae1bc`
(retirement fixtures), both pushed to `tunix_dev_patches`. Device-specific
uncertain-request handling terminates the service; reference-client UNKNOWN
semantics have separate service-execution coverage. The D6 injected DMA cases
exercise raw driver ownership/retirement rather than claiming end-to-end network
or application recovery.

## General PCI discovery, stage 1 (2026-10-24)

Read-only configuration transports and the boot inventory now live separately
from the Q35 activation harness. `run_resource_laboratory()` consumes the completed
inventory and owns the narrow configuration writer, resource acquisition and
IOMMU test entry. Ordinary enumeration never enters these operations. Root and
aperture selection retain their previous laboratory restrictions at this first
checkpoint; the following stages replace those restrictions with firmware data.
Host PCI/parser and BAR rollback tests and the production GPR audit passed.

## General PCI discovery, stage 2 (2026-10-24)

The boot adapter now obtains roots from the copied uACPI namespace and routes
configuration reads through MCFG by segment and bus. General discovery has no
Q35 identity, aperture placement or single-allocation requirement. Pure routing
checks reject ambiguous bus coverage, physical aliases, misalignment and overflow;
the host adapter also excludes boot memory, modules, kernel, framebuffer and known
APIC/HPET/IOMMU registers. Explicit discovery enables the existing restricted AML
profile by default. Q35 identity and fixed resource policy remain in the activation
harness only. Firmware-driven BIOS inventories matched QMP under no/Intel/AMD
IOMMU firmware. Routing/parser and ACPI resource ASan/UBSan checks and the GPR
audit passed. Per-root failure publication and AUTO selection follow in stage 3.

## General PCI discovery, stage 3 (2026-10-24)

Configuration access limits can now vary by function. The boot snapshot records
complete/unsupported/failed outcomes per root and a complete/partial/unavailable
aggregate. Each root is transactional; parent indexes are rebased when appending
completed roots. Overlapping roots are rejected before any configuration reads.
Capacity exhaustion is explicit and never publishes a truncated root. The Q35
activation harness requires a complete snapshot. AUTO transport selection prefers
MCFG and considers x86 mechanism #1 only when MCFG is absent and the CF8 selector
probe succeeds; it never fills ECAM holes or hides invalid firmware. Explicit
legacy still requires firmware roots. No mechanism writes configuration data.
Host tests cover mixed access limits, multiple segments, independent root rollback,
parent rebasing and pre-access topology rejection. BIOS and OVMF inventories match
QMP under no/Intel/AMD IOMMU firmware; production GPR audit passed. AUTO remains
opt-in until stage 4 installs normal-boot error handling and the summary.

## General PCI discovery, stage 4 (2026-10-24)

`PCI_DISCOVERY=auto` is now the normal boot default. Namespace discovery follows
it unless explicitly overridden. AUTO logs unsupported/failed namespace discovery
and continues without a root snapshot; failed/partial PCI enumeration is likewise
nonfatal. Explicit ECAM/legacy profiles still require complete enumeration, and
activation remains separately gated. Malformed foundational ACPI tables retain
the existing early boot failure contract; AUTO does not weaken MADT/FADT parsing.

The pre-userspace info summary reports validated, printable root-table OEM IDs and
RSDP revision, enabled versus online CPUs, interrupt topology, selected/available
timers, firmware record counts, root access/outcomes, standard BDF/class/IDs and
capabilities, inventory completeness, and actual laboratory IOMMU engine state.
Firmware-table presence never implies enabled isolation. Detailed AML allocation,
resource window and cleanup evidence is debug-level; namespace/acquisition tests
request LOG_LEVEL=3. PCIe link speed/width decoding remains deferred.

BIOS/OVMF AUTO inventories match QMP under no/Intel/AMD IOMMU firmware. An i440FX
(non-Q35) BIOS boot selected CF8 automatically and reached userspace. All ten BIOS
AML injection cases passed, including a valid unsupported extra root yielding a
partial inventory, rejected operation-region access and cleanup with continued
boot. The namespace runner now removes stale serial files before starting QEMU,
preventing results from earlier runs being accepted during startup. ACPI/PCI host
checks and the production GPR audit passed.

## General discovery contracts and stage 5 qualification (2026-10-24)

The generic scanner, firmware root adapter, transports and summary contain no
Q35 identity/layout requirement. `kernel/pci/q35.cpp` is solely the explicit
activation harness; it validates its fixture after general discovery and owns
its restricted writer. The inventory's configuration interface has no write
operation. Legacy CF8 writes select a read transaction and restore the previous
selector; they never write CFC configuration data.

The copied namespace supplies root identity and bus bounds; MCFG supplies access
routes, not root ownership. AUTO prefers ECAM and only considers x86 mechanism
#1 after an absent MCFG and a successful serialized selector probe. It does not
invent roots, renumber bridges, fill ECAM holes or enable bus masters. Explicit
`legacy` is a diagnostic override. Both access paths require firmware roots.
Every root's entire advertised bus range must have supported configuration access;
a missing route makes that root unsupported without publishing part of it.

`Discovery` retains up to 32 root outcomes and 512 total functions. Independent
completed roots survive another root's failure. Per-root counts/parent indexes
refer to the aggregate immutable boot inventory. Overlapping or inverted root ranges are rejected
before access, malformed capability chains roll back their root, and exhausting
the aggregate function budget discards the whole affected root. Partial snapshots
are diagnostic and cannot enter the activation harness. The existing
`diagnostic_only` function flag also records unknown/ambiguous capabilities and
limited legacy configuration visibility; it is not a driver-binding decision.

Firmware-dependent operation regions, ACPI initialization/ownership, unconfigured
bridge setup, ARI/SR-IOV enumeration and hotplug remain outside this boot profile.
These limits are reported rather than replaced by Q35 assumptions. Some physical
firmware therefore still cannot supply a usable root snapshot. No physical-device
qualification or AMD-Vi completion is claimed by these emulator checks.

Permanent non-Q35 tests are `test-pci-pc` and `test-pci-pc-uefi`: i440FX with two
multifunction bridge entries and downstream endpoints, MCFG absent, AUTO selecting
CF8, with every discovered function compared against QMP. The PCI runner also
requires the platform summary before userspace and verifies that inventory alone
does not claim enabled isolation. Namespace injection rejects unsupported AML,
proves zero retained interpreter allocations/maps, and checks that rejection
publishes no PCI functions while AUTO still reaches userspace. Host coverage
includes multiple segments/windows, nonzero starting buses, mixed configuration
limits, ambiguous/overflowing apertures, independent-root rollback, parent-index
rebasing and aggregate capacity exhaustion. These are functional checks.

Validation completed on the N100 with sequential two-vCPU KVM guests:

- Full `make -j2 test` host suite, including ASan/UBSan and new routing/publication
  limits; GPR audits in every changed kernel profile.
- Q35 AUTO BIOS/OVMF inventories under no/Intel/AMD IOMMU firmware; i440FX AUTO
  BIOS/OVMF inventories; explicit CF8; explicit ECAM rejection without MCFG.
- All ten AML injection cases on BIOS and OVMF, including partial discovery and
  rejected-namespace continuation with zero published functions.
- Q35 resource/BAR acquisition on BIOS/OVMF under all three firmware profiles.
- Intel VT-d D5 userspace grants and D6 quarantine/invalidation-timeout containment
  on BIOS/OVMF, including actual DMA, interrupt isolation and remapped keyboard.
- Service AUTO, required WAITPKG and feature-masked fallback. Required WAITPKG
  had usable mask 0x2 after qualification, a validated common TSC, 1,637 worker
  hardware attempts, 298 dispatcher attempts and zero PAUSE fallback. Masked
  AUTO had zero hardware attempts and passed through fallback.
- Production SELF_TESTS=0/SCHED_DEBUG=0 Bash BIOS/OVMF boots, 5 GiB UEFI RAM,
  BIOS VGA and UEFI RGB keyboard/editing/EOF checks; discovery-off boot.

All 28 final validation jobs passed. Commands/results and logs are retained in
`build/pci-general/validation/`; detailed QMP/serial evidence remains in the
individual target result directories. The maintained QEMU submodule was unchanged.
These results qualify the implemented discovery profile, not physical hardware
ownership, firmware takeover or performance. AMD-Vi completion remains deferred.


## Physical ACPI runtime implementation sequence (2026-10-24)

The next stages use the same platform process on every machine; QEMU BIOS/OVMF
and injected firmware provide fixtures, never production identity checks:

1. Persistent interpreter lifetime, concurrency-safe allocation/mapping adapters,
   preallocated IRQ-safe work submission and blocking callback workers.
2. Live firmware/FACS mappings and controlled SystemMemory/SystemIO/PCIConfig
   operation regions, with resource/cache-alias exclusions and host tests.
3. Full uACPI initialization, ACPI-mode transition and `_INI`, with the SCI
   registration plumbing needed by upstream initialization.
4. General firmware resource reservations and root ownership/capability reporting,
   including supported `_CRS` semantics and conservative `_OSC` negotiation.
5. SCI/GPE/fixed-event/Notify execution and lifecycle tests, followed by the
   complete BIOS/OVMF and service regression matrix. INTx routing, EC-dependent
   firmware and hotplug must remain explicitly unsupported until their respective
   adapters are implemented and qualified; do not advertise them through `_OSC`.
6. Physical Intel/AMD qualification is a separate follow-up. VM qualification
   does not establish a motherboard-specific handoff/reset guarantee.

The runtime option starts disabled while the adapters are being built. The
existing discovery-only profile remains available for comparisons and rejection
coverage. Runtime ownership is boot-long; no arbitrary userspace AML evaluation
or live interpreter reset is introduced.

### A1: persistent interpreter and workers

Implemented behind `ACPI_RUNTIME=1`, with the discovery-only hardware policy
still enforced. Allocation charging is atomic, copied table mappings use a
sleeping lock, and ordinary kernel callers can evaluate the retained interpreter.
GPE and notification work have separate BSP-pinned threads. Submission uses
preallocated items and IRQ-safe locks; callbacks may requeue or free their own
item, and completion waits include transitive work. There is no live reset API.
Failed unpublished initialization resets the interpreter and retires its workers.

`test-acpi-runtime` and `test-acpi-runtime-uefi` passed all ten injected-firmware
cases, including concurrent evaluation, self-requeue/free, transitive drain and
zero retained allocation/mapping counts after rejection. The discovery-only BIOS
suite also passed. Service AUTO and required WAITPKG passed; masked AUTO passed
with a forced reference clock. The fallback run exposed a socket-close ordering
race: write-error readiness could become visible before peer EOF. Teardown now
publishes EOF first, including full shutdown, before descriptor disposal/wakeups.

The final required WAITPKG run passed common-TSC/CPL3 qualification with zero
PAUSE fallback. Its two vCPUs were pinned to 1/2 and helpers to 0/3, including
repinning late KVM helpers before service execution; the final affinity audit
passed. One earlier run correctly rejected an unqualified common TSC; another
completed guest checks but failed the late-helper affinity audit. These are
functional results, not performance evidence. Logs/reports are retained under
`build/acpi-runtime/validation/`. Live regions, SCI synchronization and firmware
takeover remain subsequent stages; the QEMU fork is unchanged.

### A2: live firmware and operation-region access

The staged `ACPI_RUNTIME=1 ACPI_HARDWARE=1` profile now uses live SystemMemory,
SystemIO and PCIConfig adapters. The same upstream PCI namespace/bridge resolver
and validated MCFG/legacy routing run on every platform. No production code
recognizes Q35 identities or fixture BAR addresses. Basic PCI header writes stay
under device ownership control; CF8 accesses share the inventory selector lock.
Kernel controller, keyboard, console and clock resources remain protected.
Hardware-profile initialization errors stop boot; a reset of interpreter objects
is not evidence that firmware hardware writes were rolled back.

Multiboot2 requests and validates the optional EFI memory-map tag, including
descriptor stride/version and range arithmetic. Live firmware mappings choose WB
when supported by firmware RAM/cache metadata and otherwise UC; unsupported
cache-only descriptions, read/write protection conflicts and ambiguous overlaps
are rejected. Allocator, module, boot-information, kernel and display aliases are
excluded. Ordinary UC mapping APIs cannot create conflicting aliases of firmware
pages selected as WB. Table copying follows the same cache policy. The validated
FADT's preferred FACS pointer maps the actual physical synchronization structure;
ordinary table maps remain private copies. These rules follow the
[Multiboot2 memory-map format](https://www.gnu.org/software/grub/manual/multiboot2/html_node/Boot-information-format.html)
and [UEFI memory/cache requirements](https://uefi.org/specs/UEFI/2.11/02_Overview.html).

Register/ECAM maps have 256 bounded lifetime records. A short IRQ-safe lock pins
the record through one native-width MMIO instruction; allocation and page-table
retirement occur outside that lock. This is firmware control-plane serialization,
not a driver data-path API. SystemIO handles validate complete widths against
their extents. Live regions remain bounded to 1 MiB each and the managed device
VA arena; allocation/unsupported cases fail explicitly.

Validation passed with sequential two-vCPU KVM guests:

- Full host suite, including EFI descriptor/cache/protection/alias-policy tests
  and FADT 32/64-bit FACS selection; production GPR audits.
- BIOS and OVMF on Q35 and i440FX: injected AML reads the fixture's BARs through
  PCIConfig, then performs MMIO and PIO writes whose device counters prove actual
  transactions. No test-supplied BAR address enters the production adapter.
- Controller, keyboard-port and allocator-RAM access rejection with explicit AML
  region failure and fail-stop evidence on both machines/firmware modes.
- Live FACS physical mapping, matching cache policy, conflicting-alias rejection,
  exact mapping retirement, persistent evaluation and the discovery-only negative
  matrix on BIOS/OVMF.
- BIOS VGA and OVMF RGB keyboard/Bash tests, plus a production 5-GiB UEFI Bash boot.
- Service AUTO, required WAITPKG and feature-masked AUTO with forced reference
  time. Required WAITPKG qualified common TSC/CPL3 and recorded 1,833 worker and
  229 dispatcher hardware attempts, with zero PAUSE fallback. Masked AUTO recorded
  zero hardware attempts. All three final affinity audits passed with vCPUs on
  1/2 and helpers on 0/3, including late-helper repinning.

Commands/logs are retained in `build/acpi-hardware/validation/`; fixture serial
results are in `build/acpi-hardware/results/`. This is functional VM coverage.
The reduced uACPI build still excludes SCI/global-lock events and `_INI` execution;
A3 supplies those. Shared firmware/device reservations and remapper transition
coordination remain A4 gates, so this staging option currently excludes
`PCI_RESOURCES=1`. DataTableRegion, EC-dependent firmware, INTx links and hotplug
remain explicitly unsupported; no native ownership is advertised for them.
The QEMU fork is unchanged and no physical-device qualification is claimed.

### A3: full initialization and SCI plumbing

`ACPI_HARDWARE=1` now builds full uACPI, enters ACPI mode, loads the namespace,
installs SCI/global-lock delivery, and executes namespace initialization. This
runs `_INI`/`_STA`/`_REG`; upstream's successful traversal does not prove that every
optional firmware method succeeded. Tunix still rejects recorded initialization
errors before publishing usable roots. Discovery-only builds remain available.

SCI defaults to level/low and honors explicit MADT interrupt overrides. Routes
are BSP-affine and retain stable callback storage; removal masks and drains
accepted vectors before context release, with fail-stop on uncertain retirement.
Work completion first synchronizes in-flight BSP interrupts. IRQ logging uses a
bounded preallocated ring and ordinary notification worker. The fixed power-button
handler reports events without initiating shutdown. GPE enabling and Notify policy
remain A5 work.

FACS reads for the real firmware global lock are tracked live accesses. HPET
observation for AML `_STA` is allowed, with writes still excluded. SystemIO handles
are allocation-free checked extents; actual transactions enforce protected ports.
Fixed GAS mappings are prepared before SCI publication, avoiding allocation under
uACPI's register spinlock. Two documented vendor changes preserve SystemMemory
when splitting PM1 event blocks and eagerly map fixed registers; invalid advertised
register mappings fail initialization. See `third_party/uacpi/README.tunix.md`.

Validation: the sanitizer host register harness passed, as did GPR auditing,
discovery-runtime rejection/cleanup regression, and all eight hardware cases each
under BIOS and OVMF. Both Q35 and i440FX prove injected `_INI` execution, live
PCI/MMIO/PIO accesses, resource rejection, and three separately triggered/acknowledged
SCI power-button events per positive guest. Logs are under
`build/acpi-hardware/results/`. Shared ownership/remapper coordination remains A4;
this profile is still opt-in and cannot be combined with device assignment yet.

### A4: firmware reservations and ownership coordination

A generic, allocation-free ownership index now arbitrates firmware and device
extents in memory, I/O and segment-qualified PCI-function namespaces. Its 1,024
records are boot-long: same-owner aliases may overlap, conflicting owners cannot,
and saturation rejects admission without removing earlier claims. The short
IRQ-safe lock covers metadata only. Root/bridge placement still uses the separate
hierarchical resource registry; a placement window alone never grants access.

Firmware regions, fixed registers, FACS, PCIConfig opens, root consumer windows
and PNP0C01/PNP0C02 system resources reserve their extents before device acquisition.
System IDs are recognized through either `_HID` or `_CID`. System-resource address
descriptors remain reservations even when labeled Producer; only PCI root windows
are allocation apertures. Existing checked fixed/untranslated resource semantics
apply. Unsupported descriptors fail explicitly; IRQ/ISA DMA remain owned without
an assignment API. This does not implement translated/subtractive resource routing.

Each root receives a PCI `_OSC` revision-1 query with zero optional support and
zero requested control. Missing `_OSC` is allowed. Malformed results, status errors
or unsolicited bits reject the hardware profile; no native hotplug, PME, AER,
SHPC or other unimplemented service is advertised or taken from firmware.

Device claims share the index before hardware access, including known EDU BAR
extents before quiescence reads. A later AML reservation cannot reopen an assigned
BAR/function. The variable-sized pci-testdev acquisition fixture remains limited
to discovery-only operation: live firmware needs known complete extents before
changing decoding. This is a laboratory admission limit, not a chipset assumption
in the platform parser. Physical device assignment remains separately gated.

The generic SCI pause/resume protocol closes kernel evaluation admission, drains
callbacks with SCI live, retires accepted vectors, then permits remapper activation.
If retirement publishes more work, delivery is restored before draining/retrying.
The bounded transition retains firmware state and callback storage; resumed routes
use the new remapper. Delivery suspension is not device/DMA quiescence evidence.
The EDU VT-d laboratory now exercises this protocol with live ACPI enabled.

Validation passed: sanitizer ownership tests cover both conflict directions,
segment separation, same-owner aliases, bounds, saturation and unchanged prior
claims after rejection. BIOS/OVMF fixtures on Q35/i440FX cover `_CID` system
reservations, real region transactions, SCI delivery, malformed/unsolicited `_OSC`
rejection, and protected-resource failures. VT-d MSI isolation and remapped
keyboard/SCI delivery passed with live ACPI on BIOS and OVMF. Logs are under
`build/acpi-hardware/results/` and `build/acpi-ownership/iommu-interrupts/results/`.

### A5: runtime events and default platform lifecycle

Normal boot now enables `ACPI_RUNTIME` when namespace discovery is enabled and
`ACPI_HARDWARE` when runtime is enabled. `ACPI_RUNTIME=0` retains the restricted
boot-discovery path; `ACPI_HARDWARE=0 ACPI_RUNTIME=1` retains its interpreter.
Discovery-specific tests select those profiles explicitly. PCI scanning remains
read-only; ACPI initialization and exclusive device acquisition are separate
operations with their own ownership rules. No default userspace device grant is
created.

A root Notify handler is installed before namespace initialization, and runtime
GPE handlers are finalized after root/resource discovery. Notify reports events
without rebinding devices or changing ownership. GPE work executes on ordinary
BSP workers; hardware fixed-event acknowledgment remains in the bounded IRQ path.
A per-source budget permits 4,096 interrupts per 100 ms. Excess delivery masks
that source, emits a diagnostic, sends fatal NMIs to peers and halts locally while
retaining firmware state. This is interrupt/CPU containment, not proof of device
or DMA quiescence. `ACPI_STORM_TEST=1` selects four events per 60 seconds solely
for bounded functional qualification.

The fixtures now exercise real PCI hotplug GPE/Notify delivery on i440FX, matching
the newly inserted slot's namespace notification. This does not implement native
hotplug: the event remains firmware-owned and no automatic driver grant or bus
reconfiguration follows. Injected AML exercises Notify install, transitive drain,
uninstall and absence of further callbacks into the retired handler. Q35/i440FX
power-button fixtures exercise repeated fixed SCI delivery; the separate storm
profile proves masking and peer fatal NMI under BIOS and OVMF.

Remaining physical-platform gates are explicit:

- Qualification on physical Intel and AMD firmware, including real SMM/global-lock
  contention, ACPI-mode handoff and device reset/teardown behavior. QEMU checks do
  not establish these motherboard-specific properties.
- EC-dependent operation regions, DataTableRegion live views and other unsupported
  region spaces; low-memory firmware mappings remain excluded by the current
  borrowed-memory policy.
- Additional resource semantics (translated/subtractive/dynamic windows, broader
  descriptor support), unconfigured bridge allocation, PCI INTx `_PRT`/link-device
  routing and shared IRQ policy. Unknown cases fail instead of using Q35 values.
- Native hotplug, power/suspend/wake policy and native PCI service ownership. The
  current `_OSC` exchange is query-only with zero requested control.
- General physical driver assignment and proven firmware relinquishment. Unmapping
  an AML region never releases its boot-long reservation. AMD-Vi completion and
  qualification remain deferred to the separate system as requested.

Final A5 validation passed with sequential two-vCPU KVM guests:

- Full host suite (ASan/UBSan where configured), production GPR audits, formatting
  and whitespace checks; queued-spinlock stress remained excluded.
- Hardware fixtures, discovery-only persistent-runtime rejection/cleanup, and
  default PCI/QMP inventory on Q35 and i440FX under BIOS and OVMF.
- BIOS VGA and UEFI RGB keyboard/input lifecycle tests with the full userspace
  suites; a production `SELF_TESTS=0 SCHED_DEBUG=0` UEFI Bash boot with 5 GiB RAM.
- Pinned service AUTO, required WAITPKG and masked AUTO with forced reference
  time. All affinity audits passed (vCPUs 1/2, helpers 0/3). Required WAITPKG
  qualified common TSC/CPL3, recorded 2,112 worker and 292 dispatcher hardware
  attempts and zero PAUSE fallback. Masked AUTO recorded zero hardware attempts.
- D5 confined EDU service and D6 late-DMA quarantine/invalidation-timeout tests
  with live ACPI on BIOS and OVMF, including remapped SCI delivery after successful
  runs and required runtime evidence in intentional failure runs.
- Discovery-only BAR acquisition and VT-d fault-overflow containment regressions
  under BIOS and OVMF. The storm fixtures separately prove masked SCI delivery
  and peer fatal NMI with a small injected budget on both firmware modes.

The 22-job main matrix and four compatibility jobs all passed. Commands/results,
serial output and affinity audits are retained in `build/acpi-final/validation/`;
detailed fixture outputs remain under their target build directories. An initial
storm run reached containment but its simultaneous fatal records interleaved;
printing the containment record before sending peer NMIs fixed the diagnostic,
and both firmware modes then passed. These are functional emulator results, not
physical qualification or performance measurements. The QEMU fork/pin is unchanged.

## General device-management work (P1–P4)

This continuation implements kernel mechanisms up to the userspace capability
policy boundary. It preserves direct granted MMIO/DMA data paths; initialization,
isolation, interrupt routing and revocation remain kernel control-plane operations.
No new userspace hardware authority follows from discovering a function.

1. P1: immutable epoch/record catalog, conservative isolation groups, separate
   reset scopes, PCIe/ACS/requester metadata and explicit outstanding obligations.
2. P2: generic firmware-derived root/bridge resource accounting and exclusions,
   with no chipset address constants or host-bridge identity checks.
3. P3: exclusive provider-based acquisition. Device-specific quiescence and known
   extents are explicit inputs; BAR probing is never discovery. Existing emulator
   devices are adapters that exercise this same mechanism.
4. P4: whole-unit IOMMU takeover planning over firmware scopes and all affected
   requesters, with unresolved ownership/reserved mappings refusing activation.

After these mechanisms are validated, define userspace capability subsets and
reviewed manifests before general driver grants: MMIO pages/register permissions,
DMA allocation and mutation limits, IRQ/vector permissions, lifecycle/reset rights,
manager delegation and recovery policy. Physical qualification, AMD completion and
advanced optional PCIe facilities remain separately identified acceptance gates.

### P1 catalog checkpoint

Boot now publishes a kernel-only immutable catalog alongside inventory. Record
IDs are one-based within a nonzero discovery epoch. It reports requester aliases,
observed ACS capability/control bits, PCIe type/link status, advertised FLR and
secondary-bus reset scope separately from isolation groups. No ACS control is
changed and advertised FLR is not proof of reset/reuse safety.

Grouping is deliberately conservative: multifunction slots and shared requesters
are inseparable; an upstream path separates children only with explicit enabled
source validation, translation blocking, request/completion redirection and
upstream forwarding, and without direct-translated forwarding. Unresolved root
fabric is grouped across roots/segments. This may overgroup hardware; it must not
invent isolation from absent capabilities. Firmware-specific aliases still need
IOMMU scope resolution. Incomplete inventory and unsupported extensions remain
explicit obligations, as do firmware handoff, resources, DMA isolation and the
future service policy. Catalog membership never authorizes assignment.

Register definitions were cross-checked against the primary
[Linux PCI register definitions](https://raw.githubusercontent.com/torvalds/linux/master/include/uapi/linux/pci_regs.h);
no implementation code was imported. Sanitizer host tests cover epochs, enabled
versus merely advertised ACS, grouping, separate reset scopes and failed reads.
BIOS/OVMF Q35 no/Intel/AMD-IOMMU inventory comparisons and i440FX discovery passed
with two KVM vCPUs. These test observations do not qualify physical isolation.

### P2 resource-tree checkpoint

Normal complete discovery now builds a boot-owned resource tree from every AML
root and configured bridge, independently of the laboratory flag. There is no
Q35 host identity, ECAM-base range or top-of-RAM constant in this mechanism.
Root ownership is explicit: a function cannot borrow a different root's aperture.
Segmented bus namespaces and nested 32/64-bit bridge windows are checked before
publication. Unsupported/contradictory windows leave acquisition unavailable.

Exclusions combine firmware operation-region reservations, non-reserved boot
memory, explicit kernel/boot-block/module backing, the framebuffer, architectural
legacy ports/low memory, discovered APIC/HPET/PM registers, and copied ECAM and
IOMMU register ranges. Generic E820 reserved holes are not presumed to be RAM or
free PCI space. Exclusions crossing window boundaries are split into the deepest
owning windows. Later firmware reservations are rechecked through the shared
ownership ledger when committing a claim. Uncertain/failed claims remain held.

The resource registry also provides nonmutating conflict checks and bounded,
aligned gap searches. These are control-plane primitives, not permission to
relocate devices. This stage imports assigned windows; it does not program
unconfigured bridges, relocate BARs, infer unknown BAR extents, or select memory
cacheability. Such programming requires device handoff and further constraints.

Sanitizer tests cover non-Q35 addresses, two segments with nonzero root buses,
nested above-4-GiB windows, exclusions crossing a bridge boundary, cross-root
claim rejection, gaps, and retained partial failure. BIOS and OVMF acquisition
matrices passed with no/Intel/AMD IOMMU firmware (two KVM vCPUs); the AMD profiles
exercise firmware/resources, not AMD-Vi DMA qualification.

### P3 acquisition checkpoint

`acquire_device()` is a kernel-only, externally serialized control-plane protocol.
It binds the catalog epoch/record and owner, reserves configuration, checks live
identity/assigned BAR values, reserves every provider-supplied extent, invokes
trusted device quiescence, verifies BME clear, probes/restores BARs, compares the
complete result to those extents, and finally restores decoding with BME off.
Any attempted claim or hardware failure leaves a terminal retained record. It
never releases ownership on the strength of a failed operation or publishes a
userspace grant. Current boot epochs are stable; hotplug would require an epoch
lease and explicit removal protocol before using this interface concurrently.

Providers must establish firmware/driver handoff and review diagnostic capability
coverage for the specific device. The inventory flag also covers conventional
PCI endpoints, so it alone cannot distinguish a known EDU from an unknown device.
Ambiguous capabilities and the unimplemented translation/virtualization extensions
remain rejected. There is no generic physical-device provider or blanket fallback.
The reviewed EDU adapter supplies its complete documented BAR and checks idle DMA,
computation and interrupts. The variable-size pci-testdev destructive-probe test
remains separate, explicit, and forbidden with live firmware.

The resource fixture transport now routes through all copied ECAM allocations;
it no longer tests a Q35 host ID, fixed ECAM placement or a single firmware root.
The single-unit IOMMU emulator harness remains explicitly limited. An unrelated
erroneous laboratory invocation in the early interrupt-test failure branch was
removed: acquisition runs only after discovery and its dependencies are ready.

Sanitizer coverage injects failures throughout the production acquisition path,
checks stale epochs, changed BARs, partial claims, busy devices, extent mismatch,
terminal retries, and ordering before hardware writes. BIOS/OVMF resource matrices
pass through the generic EDU path and retain QMP extent comparisons.
The live-ACPI BIOS VT-d DMA suite also passes after the acquisition refactor.

### P4 whole-unit takeover checkpoint

`TakeoverPlan` resolves every function in a complete discovery epoch through the
copied DMAR/IVRS scopes. It partitions members by hardware unit, retains requester
aliases, checks agreement with the PCI catalog, and refuses unresolved scope,
unsupported translation extensions, conflicting/overlapping unit registers,
reserved-memory requirements or stale/incomplete discovery. Multiple segments
and units are represented without assuming a bus-zero root or an IOMMU address.
Current reserved-memory policy is refusal; no RMRR/IVMD identity map is invented.

Each unit needs trusted platform evidence covering firmware/SMM/non-PCI sources
and device-specific handoff for **every** member, including aliases and devices
that will stay blocked. A final whole-set identity/BME check follows the last
callback and is repeated when consuming the handoff. A failed or partially
performed handoff is terminal and retained. Clearing BME alone does not prove
DMA drain or IRQ silence. The protocol is noncopyable and a unit transition can
be consumed only once. Activation failures cannot retry as fresh transitions.

The engine now requires this plan instead of an arbitrary `Scope`; DMA attachment
and PCI MSI entries accept only requesters in its consumed unit. The caller pins
the immutable catalog/discovery, serializes ownership, and retains the transport
until all planned transitions are terminal. There is no userspace assertion path.
The planner supports multiple units; the current emulator activation harness
still deliberately exercises one unit. The engine still has bounded domain/table
capacity and one trusted IOAPIC remapping bank. These are implementation limits,
not facts inferred from a host chipset.

The only active platform/device handoff provider remains the explicit emulator
fixture. Its chipset/AHCI checks are confined to `kernel/iommu/laboratory.cpp`;
they are not physical-hardware ownership procedures. General physical providers,
firmware-managed DMA handoff and reserved-region policy still require review and
qualification. AMD-Vi completion remains deferred to the other system; Intel is
the exercised DMA/remapping backend here. No new QEMU patch or pin was needed.

Sanitizer tests cover independent units in nonzero segments, conventional requester
aliases, unknown/reserved firmware records, missing members, stopped-device
restarts, changed epochs/counts, overlapping register apertures, partial failures,
and refusal before whole-unit completion. These checks establish protocol behavior,
not physical platform safety or performance.

### Next boundary: reviewed userspace hardware authority

P1–P4 supply kernel control-plane mechanisms. They intentionally leave catalog
service-policy obligations unresolved. The next design work should define:

- Which isolation-group members a manager must jointly own, and how its authority
  can be delegated to a service and revoked on manager/service death.
- Which complete MMIO pages/register blocks may be exposed, their memory types,
  and which control registers must remain mediated. BAR ownership alone is not a
  safe userspace register allowlist, especially for MSI-X tables and DMA controls.
- DMA arena sizes, directions, IOVA limits, pinning charges, mutation rights and
  whether a service may submit addresses outside a fixed prepared arena.
- IRQ source/vector permissions, CPU placement, notification coalescing and
  acknowledgment. Device interrupts still enter the kernel on current hardware.
- Reset scope, recovery/restart authority and the independent gates for reclaiming
  backing versus safely reusing a device after an uncertain failure.

Granted device data paths should remain direct where isolation permits: mapped
MMIO, owned DMA buffers and shared rings. The kernel mediates setup, protection,
interrupt routing and lifetime changes; it need not proxy every device operation.
The existing confined EDU grant ABI remains a laboratory protocol, not a general
manifest. UINTR/FRED, physical qualification, AMD backend completion, hotplug,
arbitrary BAR relocation and advanced PCIe translation facilities remain separate
work rather than implicit additions to that ABI.

P4 validation on the N100: all 19 sequential jobs in
`build/device-general/validation/results.json` passed: full host suite; BIOS/OVMF
VT-d DMA, remapping, confined EDU service, late-DMA retirement, invalidation timeout
and overflow containment; BIOS/OVMF resource matrices; i440FX OVMF discovery; and
pinned service AUTO, required WAITPKG, and masked AUTO fallback. Two KVM vCPUs were
used throughout VM validation. Affinity reports verify vCPUs 1/2 and helpers 0/3
for the service profiles. WAITPKG had common-TSC/CPL3 qualification, 1,923 worker
hardware attempts, 206 dispatcher attempts and zero PAUSE fallbacks; masking
produced zero hardware attempts and real PAUSE/parking. These are functional
results, not performance comparisons. Final focused takeover host tests and
BIOS/OVMF VT-d runs also passed after the last bounds/constant-initialization checks.
Raw serial/QMP/fault-injection evidence remains in the individual target build
folders; orchestration logs and affinity evidence are in `build/device-general/validation/`.
