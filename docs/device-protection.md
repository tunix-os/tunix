# Device protection and PCI/IOMMU architecture

Normal boot uses firmware-driven read-only PCI inventory and persistent ACPI
initialization, live regions, reservations and SCI/GPE/Notify delivery. `_OSC`
requests no native control. `ACPI_RUNTIME=0` retains discovery-only operation.
Default `make run` / `make run-uefi` use Q35 with an emulated IOMMU and
`IOMMU_BOOT=1` activates the reviewed virtual-platform runtime described below.
Normal init can launch the reviewed signed NIC service, and an explicit disk-root
profile adds kernel AHCI. General EDU grants and fault injections remain laboratory opt-ins.

D0–D6 are qualified for the bounded Intel VT-d and AMD-Vi Q35 laboratory profiles. Generic
catalog/resource/acquisition/takeover mechanisms (P1–P4) are implemented, but
general userspace authority, physical handoff providers and physical qualification
remain gates. [AMD validation](amd-validation.md) records the backend fixes,
BIOS/OVMF coverage and remaining physical/multi-engine limits. `include/tunix/device.h` defines the laboratory version-3 ABI.

[N100 physical-platform preparation](n100-hardware.md) records the actual board's
firmware/PCI inventory, production-parser replays and remaining physical gates.
Its two VT-d engines require four-level translation; its graphics RMRR and
firmware ownership require a physical handoff policy distinct from the Q35 fixture.
The design below specifies the intended general v1 design, including requirements
beyond that laboratory ABI; implementation sections state its actual limits.
This plan owns architecture, implementation status and acceptance gates; the
[D0 contract](device-contract.md) owns detailed protocol, lifetime and locking rules.
Neither document makes an unimplemented requirement a qualified guarantee.
[Historical notes](historical_notes.md#device-protection-and-emulator-qualification)
retain the emulator failures and past qualification evidence.

The accepted initial authorization path is the kernel-first
[service-role plan](service-identity.md): build-authenticated executable identity,
compiled role ceilings and controlled service launch. A userspace manager
hierarchy is deferred. The existing EDU manager/ticket adapter remains a laboratory
consumer while that path is implemented; the manager delegation contracts below
apply to that adapter and future delegated authority, not a prerequisite policy
daemon for first-party services.

Build kernel-enforced device ownership around a group-scoped grant. Keep PCI
configuration, address translation, interrupt routing and revocation in the kernel;
let the userspace driver manage approved registers and queues within that boundary.
Read-only discovery precedes protected acquisition and DMA activation. Both
backends have independent implementations; shared ownership contracts do not imply
shared register or invalidation protocols. The opt-in runtime adapter uses D0's
pure helpers. Network protocols and scheduler/wait optimizations remain outside
this milestone.

## Explicit N100 physical qualification

The diagnostic-only `N100_HANDOFF=1` provider completed a native activation on
the reviewed AZW MINI S / N100: both VT-d engines and interrupt remapping enabled,
restricted firmware graphics preserved, and userspace/WAITPKG tests completed.
This is separate from normal Q35 admission. Whole-board ownership remains with
the kernel/firmware; no physical device grants or restart/reuse guarantees follow.
See [platform drivers](platform-drivers.md) for source boundaries and
[N100 evidence](n100-hardware.md#first-successful-native-vt-d-activation-2026-10-30)
for readbacks and untested obligations. Statements below about physical assignment
remaining unqualified still apply to general provider/grant policy.


## Scope

| Decision | Scope and status | Reason |
| --- | --- | --- |
| Platform | Q35 with virtual Intel VT-d and AMD-Vi, BIOS and OVMF; later physical qualification of both | Reproducible fault tests without assigning a host device |
| IOMMU | Intel legacy-format translation and AMD device/I/O page tables, separate completion protocols; interrupt remapping in D4 | Both laboratory backends qualified; capability-gated independently of CPU model |
| DMA memory | Dedicated, zeroed, fixed-size objects; mappings frozen during an active grant | Avoid arbitrary-address pinning, COW hazards and live IOVA reuse |
| Interrupts | Kernel-programmed, source-validated MSI first | Avoid initial PCI INTx routing/sharing and MSI-X table exposure |
| Device test | QEMU EDU for register access, DMA and interrupts | Exercise protection before adding network-stack complexity |
| Physical PCI roots | Pinned uACPI with controlled platform adapters; physical handoff remains gated | Static MCFG enumeration alone cannot establish full platform resource ownership |
| Recovery | Revoke first; regrant only with proven isolation and reset completion | Driver exit or a timeout is not hardware completion |

IOMMU absence does not change the CPU admission baseline or prevent ordinary
BIOS/UEFI boot. It prevents sandboxed userspace DMA assignment. There is no
unprotected assignment fallback. Kernel-owned devices remain a separate policy.

## Normal virtual-platform runtime

`IOMMU_BOOT=1` is the kernel default, independent of `IOMMU_LAB`. Interactive
BIOS/UEFI targets select `QEMU_MACHINE=q35`, a split IRQ chip and
`QEMU_IOMMU=auto`: AMD-Vi on AMD hosts, VT-d otherwise. `amd` and `intel`
overrides exercise either emulator backend independently of host CPU vendor.
`QEMU_IOMMU=none` omits the virtual unit; `IOMMU_BOOT=0` keeps firmware discovery
but skips normal activation. `QEMU_MACHINE=pc QEMU_IOMMU=none` retains the older
machine profile. Laboratory targets retain their explicit fixtures and takeover.

The launch adds the fw_cfg file `opt/tunix/iommu=q35-isolated-v1`, an explicit
assertion of the reviewed virtual-platform handoff contract, not hardware
attestation. The kernel checks the default KVM CPUID signature before accessing
fw_cfg ports. Hidden KVM, unmarked launches, incomplete discovery/resources,
discovery-only ACPI and unrecognized requester ownership refuse normal activation
without device grants. Physical hardware requires a separate reviewed provider;
PCI IDs or firmware table presence alone never authorize takeover.

`kernel/iommu/platform.cpp` owns engines, takeover metadata and fault workers
for the boot lifetime. It completes a whole-unit plan and quiesces every
requester through the shared Q35 provider before enabling translation. The
provider verifies idle AHCI and a stopped AMD engine where present, retains
resource/configuration claims, and clears bus mastering with readback. It accepts
the reviewed chipset/display/bridge inventory and up to two acquired e1000e
bindings. EDU remains laboratory-only. Normal NIC acquisition reserves complete
extents and verifies quiescence before takeover. Domains enroll before interrupt
initialization; AMD tables cannot admit a requester after that boundary. Init can
then launch the signed NIC role through the same group/lifecycle/grant policy as
the laboratory. There is no identity DMA map or legacy manager FD. See
[normal NIC startup](nic.md) for capability-scoped clients and launch flags.

The explicit `AHCI_BOOT=1` extension admits one additional isolated kernel-owned
Q35 AHCI controller through the same whole-group registry; the chipset boot
controller remains blocked. Its domain enrolls before IRQ initialization. See
[storage](storage.md) for request/DMA lifetime and the reviewed provider limits.
Fault intake attributes kernel storage requesters alongside userspace devices;
unit overflow contains both kinds of owner. Hardware fault status and a software
intake flag bracket attribution so rejected storage DMA cannot be reported as a
successful read or write. No competing fault consumer or raw userspace disk
authority is introduced.

Common interrupt initialization pauses SCI delivery, retires disposable test
routes, installs remapping and resumes SCI. AMD route preparation remains
sleepable; commit masks interrupts briefly. Per-unit fault IRQs mask their source
and wake an ordinary scheduler-managed worker. Bound engines use device-runtime fault intake
and its attributed retirement/containment policy; storage-only engines use the
platform consumer with the same kernel-owner attribution. Engines without an
admitted driver retain fatal handling for unexpected traffic. Translation, ownership and backing remain intact on uncertain faults. Failures after selecting takeover stop boot; there is no partial hardware
rollback. General device attachment and physical handoff remain separate work.

The normal platform summary reports:

```text
DMA=active (default-deny) interrupt-remapping=active
```

Run `make -j2 test-iommu-boot IOMMU_TEST_VENDOR=amd` and its `-uefi` variant;
repeat with `IOMMU_TEST_VENDOR=intel`. These build production images without
self-tests or device fixtures and check Bash input through PS/2 plus live SCI.
`tools/iommu_boot_test.py` also provides `unmarked`, `hidden-kvm` (use
`--cpu host,migratable=off,kvm=off`), `unknown`, `disabled` (requires an
`IOMMU_BOOT=0` image), and injected `fault` profiles. Serial logs and command
JSON are retained under its `--output` directory. `test-fw-cfg` checks the bounded
file parser under ASan/UBSan and is included in `make test`. Always run VM
profiles sequentially. Emulator results do not establish physical isolation.

The 2026-10-26 KVM qualification on the Ryzen 9 9950X passed both virtual
backends with BIOS/OVMF: production activation, missing-marker/unknown-device
refusal, disabled activation, no-IOMMU boot and injected fault overflow. Default
self-test/debug builds also passed with four vCPUs and 5 GiB RAM, including hidden
KVM refusal. Default smoke, UEFI and framebuffer keyboard targets passed. Host
sanitizers/GPR audit, EDU/NIC regressions, Intel multi-unit/queue checks, and
required MWAITX/AUTO/masked service execution passed. Evidence is retained locally
under `build/iommu-integration/`; these are functional results, not benchmarks.

## Code boundaries

- `kernel/firmware/`: copied tables, persistent uACPI, regions and firmware ownership.
- `kernel/pci/`: read-only discovery, catalog, resource tree and exclusive acquisition.
- `kernel/iommu/`: scope/takeover planning, vendor programming, boot-owned runtime and laboratory adapters.
- `kernel/device/`: pure contracts, resource ownership and laboratory grant runtime.
- Existing VFS, process, VM and IRQ code owns descriptor, image and mapping integration.
- `userspace/services/edu/` exercises the protection path through the service runtime.

Ordinary descriptor attenuation does not revoke mappings, and ordinary shared
objects are not DMA registrations. The PIT binding is a separate bootstrap API.
The bounded device-VA mapper maps individual ECAM function pages; do not reserve
entire ECAM apertures as permanent aliases. Resource ownership must precede access,
and conflicting allocator/firmware/cache aliases must reject acquisition.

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
7. Revocation closes admission, retires CPU aliases and accounts for posted device
   writes before certifying drain or reuse. CPU shootdown alone is insufficient.
8. Unknown topology, unsupported isolation or incomplete enumeration prevents grants
   for the affected hardware; no silently truncated inventory establishes safety.
9. Hardware faults and interrupt storms consume bounded kernel work/storage.
10. A new grant generation cannot reuse hardware resources until old activity is
    retired. A generation number does not stop an old DMA transaction.

Memory isolation does not constrain every device effect. A driver that can submit
storage commands may destroy data; a network device may transmit arbitrary frames;
a command queue may expose firmware updates or indirect privileged registers.
Admission must authorize these effects explicitly or prevent them with hardware
restrictions or a reviewed mediated interface. An IOMMU does not supply command
filtering, bus bandwidth isolation or a hard latency guarantee for other devices.

## Reviewed device policy and general admission

Use fixed kernel-reviewed policy structures with device-specific callbacks. A
policy describes supported device/revision matching, complete resources, exposed
pages and reachable command effects, DMA permissions/limits, IRQ behavior and
quiescence, posted-write retirement, drain and reuse procedures. Keep hardware
sequences in ordinary reviewed code; v1 needs no policy language, register-script
interpreter or trusted userspace manifest. These are device policies, independent
of chipset-specific test fixtures and firmware-driven discovery.

Effective authority is the intersection of the kernel-reviewed policy, the
authorized service-role scope (or later manager delegation), requested rights and enforceable hardware
protections. A manager selects a policy and narrows its limits; it cannot supply
trusted stop/reset evidence or grant powers absent from that policy. Reject a
requested restriction that the exposed hardware cannot enforce. A whole writable
page cannot offer byte-level attenuation, and direct queue access cannot promise
to filter commands that the device accepts from that queue.

General admission consumes one coherent catalog epoch, opaque record/group IDs,
the full requester/alias closure, firmware handoff, resource claims, qualified
IOMMU/interrupt protection and the selected policy. Acquire an exclusive lease on
every member of the isolation group, including members left blocked and never
mapped into the driver. A kernel/firmware-owned member prevents assignment unless
its ownership is explicitly handed over. Lease commit revalidates this evidence;
an address, successful probe or policy match alone cannot authorize it. Reset
scope remains a separate affected set with independent ownership checks.

Keep refusal conservative but attach it to the proven dependency set. A wholly
independent, completely discovered unit/group need not be disabled by unrelated
unsupported hardware. This requires proof of complete requester, alias, peer-path,
resource and firmware dependencies; partial inventory is diagnostic, not authority.
If that closure is unresolved, refuse the entire affected unit or larger region.
Whole-unit firmware/SMM/non-PCI handoff remains mandatory. Unknown BAR extents are
not free resources. Cross-engine groups remain deferred.

Capability presence and enabled behavior are different facts. Current code rejects
ARI/SR-IOV/ATS/PRI/PASID capability presence; retain that safe behavior until a
reviewed policy can positively establish a supported disabled state, its complete
topology and kernel control over re-enablement. Merely reading an enable bit as
zero is not a general exemption. Active advanced features need their own contracts.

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
separate from a supervisor's revoke/status handle. The kernel will initially issue
authority from a compiled service-role policy and controlled launch, using
verified image identity. A signature alone does not
publish a grant. Later, the bootstrap can create bounded manager authority and
managers can delegate narrowly scoped tickets. Root UID and service-name strings
alone are never authorization.

Laboratory and future delegated grant launch contract:

1. The launcher obtains a catalog entry and requests an inactive group lease.
2. The kernel returns a supervisor handle and a one-use claim ticket.
3. The launcher passes the ticket by deliberate fork/exec inheritance, closing
   unrelated inherited handles. Unclaimed tickets may survive that initial exec.
4. The driver atomically consumes the ticket. The kernel binds the grant to its
   process incarnation and returns an operating FD with mandatory close-on-exec.
5. The driver allocates DMA arenas, binds interrupts and establishes approved
   mapping reservations. `activate` freezes the resource set, installs protection
   and admits bus mastering; MMIO becomes accessible only after that succeeds.

Use synchronous setup calls and eager fixed mappings. One sleeping transition
mutex serializes setup/activation/cleanup for a grant; a separate atomic revoke
latch closes admission immediately. Retain owned completion records for hardware
that can outlive the call, without making ordinary setup an asynchronous public
protocol. No device demand paging or fault-time mapping admission is needed in v1.

Keep objects separate only where authority or lifetime requires it. Manager,
one-use ticket, operating and supervisor roles remain distinct. Fixed DMA buffers
can be grant-owned subobjects addressed by IDs; a separate buffer FD is justified
only by an independent mapping/reference requirement, never by a need to extend
DMA authority after grant revoke. Pollable IRQ descriptors are useful per queue,
with route lifetime bound to the grant. The laboratory's FD layout does not settle
the general ABI. Group, reset scope, hardware domain and backing/IRQ lifetimes
remain distinct even if some resources share an allocation.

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

The production parser retains separate copied MCFG, DMAR and IVRS records.
Validate complete table checksums, lengths, revisions, reserved fields as required,
record strides, duplicate scopes, address arithmetic and explicit limits. Preserve
the existing MADT/FADT/HPET path. DMAR and IVRS scope resolution are separate from structural parsing.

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
needed. Keep CF8/CFC as a checked segment-zero fallback when MCFG is absent
for legacy 256-byte config space. It cannot discover PCIe extended capabilities
and cannot alone qualify secure assignment. Serialize the entire address/data
transaction; do not expose the ports to drivers.

Enumerate firmware-configured reachable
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

Use the pinned [uACPI integration](../third_party/uacpi/README.tunix.md)
alongside the small early static-table parser. Run namespace evaluation later in
ordinary kernel thread context with explicit allocation, locking, event and
operation-region adapters. Validate GPR-only compilation and bound interpreter
resources and supported operation regions. Firmware AML becomes part of the
trusted platform path; restricting method selection does not make it untrusted
code safe. Failure to resolve roots/ownership leaves assignment unavailable.

A physical resource registry must reject RAM/MMIO/ECAM/firmware/framebuffer/BAR
conflicts and incompatible cache aliases. Represent root/bridge windows as parent
resources so legitimate child BAR containment is distinct from conflicting claims.
If discovery identifies an aperture
already handed to the allocator, reject takeover and repair boot reservation order;
do not reclaim live frames speculatively. Boot display, firmware devices and
kernel storage retain kernel ownership. No blanket BAR reallocation,
bus renumbering, firmware-device reset or PCI power-management takeover in v1.

## IOMMU architecture

Unit initialization and trusted whole-unit handoff have platform lifetime, separate
from a driver grant. A unit may protect kernel-owned devices before any userspace
manager exists. Grants attach eligible requesters/domains to an already-qualified
unit; driver exit does not tear down shared unit infrastructure. Kernel and user
devices use the same protection/retirement primitives. Normal Q35 boot now activates
this infrastructure without granting device authority.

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

AMD-Vi implements ordered completion tokens and interrupt remapping using the
user-approved sleepable prepare/commit API. The current QEMU qualification is
recorded in [AMD validation](amd-validation.md); physical qualification remains separate. AMD IOMMU emulation does not
establish AMD MWAITX execution,
physical isolation-group correctness or real-device reset behavior. MWAITX passthrough is an
independent emulator/CPU feature.

AMD-Vi boot publishes the default-deny device and interrupt tables before
invalidating cached entries. A unit advertising `IASup` uses
`INVALIDATE_IOMMU_ALL` and an ordered completion before route publication.
Units without the capability retain the per-requester sweep.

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
permissions for the active grant. Any supported CPU unmap only removes that view;
it never unpins the arena. If a separate buffer FD is needed, closing it drops
only its CPU-side reference. The current laboratory rejects generic unmap.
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

Page granularity and reachable command effects are authority boundaries. Review
indirect address/data windows and every command reachable through exposed queues,
including privileged effects on other functions or persistent device state.
Never expose a writable page containing MSI-X tables or other privileged controls
just because the requested byte range
excludes those registers. Either reserve the whole page or use a narrow mediated
register operation with validated offsets, widths and semantics. Config space,
ROM, routing, reset and IOMMU registers are never mapped to the driver.

Use explicit device region/backing kinds in the user VM. Reserve inaccessible VA
during preparation and eagerly publish fixed PTEs only at activation. Faults never
populate device regions. Revoke marks them dead before removing PTEs and waits for
acknowledged shootdowns. Track every alias with owning references. The subsequent
device-specific posted-write retirement sequence must prevent an old doorbell
from invalidating the idle/drain/reset proof; removing a PTE retires CPU access,
not necessarily writes already posted toward the device.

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

Recurring STATUS and IRQ ARM/ack operations use short grant/route-local
synchronization, retaining owner/image, state and lifetime checks. They must not
migrate to the BSP or queue behind device drain merely to inspect/acknowledge an
event. Use controller-affine execution only for operations whose controller
requires it. Arm/revoke serialization must prevent a late ARM from unmasking a
retired source; status can report cleanup in progress without waiting for it.

One sleeping per-grant transition mutex may span VM work and bounded device waits.
The immediate revoke latch, hard IRQ publication and fault intake do not acquire
it. Short catalog/state/FD/IRQ locks never span copies, VM work, controller RPCs or
waits. Per-unit queue locks cover bounded submission/completion bookkeeping only;
device idle, reset, IRQ retirement and command-completion waits occur outside them.
Do not hold a unit-wide sleeping mutex across a per-device wait either.

Cleanup owns its resources, allowing another grant and fault servicing to progress
while a device stalls. Use bounded worker scheduling or resumable cleanup steps;
do not make a single sleeping cleanup worker the unit's only fault consumer.
Mapping publication serializes with removal and rechecks the revoke latch; an
operation that raced with revoke remains owned until linked or undone. The
[D0 locking contract](device-contract.md#vm-admission-locking-and-memory-ordering)
defines these boundaries. No spinlock or VM lock is held while waiting for enrolled
work to drain. Hard-fault paths publish bounded work and never call into VM.

### Deferred expansion: direct userspace interrupts

UINTR/FRED remain outside D0–D8. Current device notifications enter a bounded
kernel handler and wake an ordinary driver thread. Any direct userspace backend
must preserve kernel-controlled routing, scheduling, pending-event ownership and
revocation, with a kernel-mediated fallback. The unqualified design discussion is
retained in [historical notes](historical_notes.md#deferred-direct-userspace-interrupts).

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
Publish user access only after protection is established and the device is ready;
enable bus mastering as the final hardware activation step. A trusted preparation
procedure that itself uses DMA needs its own protected mappings and retirement
ownership, without exposing registers to userspace. Rollback after hardware
publication uses the same retirement machinery as revocation; it is not ordinary
object destruction.
An explicitly selected laboratory policy may admit a device without proven reset
recovery when containment is supported and its full quarantine budget is reserved.
Such a grant is one-use until separately verified recovery; EDU starts in this class.

Revocation is one generation-scoped transaction:

1. Close the atomic revoke latch; refuse setup, activation and IRQ rearming.
   Cleanup moves the serialized lifecycle to REVOKING and drains owned operations.
2. Revoke every CPU submission/control alias and await CPU TLB acknowledgements.
   Establish device-submission retirement: the provider's ordered flush/readback,
   stop and drain sequence must account for previously posted writes, including
   writes from other CPUs. Retain the resource claims and trusted kernel access
   needed to perform it. No late doorbell may undo the resulting stop/reuse proof.
3. Block interrupt delivery through the kernel-owned mechanism, coordinated with
   the provider's stop sequence; disable bus mastering as supported by the policy.
4. Invoke the backend/device-specific isolation and drain sequence. Remove access,
   complete required translation/interrupt invalidations and account for already
   accepted transactions. Neither BME clear, reset issuance nor a CPU fence is a
   substitute for that proof. Exact register order belongs in the backend checklist.
5. Retire IRQ handlers and device references. Reclaim backing only after the
   resulting completion certificate says it is safe. Perform reset only within an
   exclusively held reset scope; a replacement grant receives a fresh generation.

The provider defines the precise order and a safe readback target. A CPU fence or
an arbitrary config read is not a universal posted-write drain. Removal, an
unreadable register or a failed flush is missing evidence; retain ownership and
escalate rather than recording success. These obligations strengthen the adapter's
DMA-drained/device-reusable evidence without adding a separate public lifecycle
phase. The pure D0 bitmask cannot establish a physical posted-write guarantee.
See the [device-I/O ordering rules](https://docs.kernel.org/driver-api/device-io.html#accessing-the-device).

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

### Fault containment and availability

Use the narrowest *proven* containment scope. Escalation depends on trustworthy
coverage and completion evidence, not on a driver's diagnosis:

| Condition | Required response |
| --- | --- |
| Ordinary command queue saturation | Backpressure or bounded admission failure; do not mark the engine failed merely because it is full |
| Attributed grant fault with working isolation | Close that grant, mask its sources and retire or quarantine it; keep independent grants running |
| Lost attribution, event overflow or uncertain unit state | Close admission for the whole affected unit/set; establish unit-wide requester/interrupt containment before resuming anything |
| Completion timeout or failed containment | Retain outstanding command ownership and all potentially reachable backing; attempt a qualified broader containment path |
| No reliable containment path | Stop the platform with resources retained |

Reserve cleanup storage, bounded fault records and command capacity for containment
before hardware publication. Each runtime fault consumer reserves room for its
unit's complete hardware log (VT-d CAP.NFR or the configured AMD event ring).
A short read leaves additional records pending for attribution. Actual hardware
overflow still triggers unit containment. Ordinary work cannot consume that reserve. A stalled
hardware queue can defeat even reserved capacity; deadlines then escalate rather
than falsely certifying completion. An overflowed log cannot establish that the
records still present identify every affected requester. Unit containment includes
kernel/firmware users, with their ownership accounted for; disabling a shared unit
must never expose untranslated DMA. Mask/coalesce storms, bound work per dispatch
and rate-limit diagnostics. No per-fault allocation or unbounded IRQ logging.

The laboratory now applies normal queue backpressure and reserves containment
capacity. A primary fault-log overflow with otherwise healthy VT-d state now closes
the affected unit's user admission, disables its EDU bus masters, revokes every
grant and masks fault delivery. Translation and interrupt remapping remain enabled;
unassigned requesters stay blocked, while kernel IOAPIC routes continue working.
All affected grant backing and group ownership remain quarantined until reboot.
There is no unit restart/recovery API. Unknown source ownership, other fault-status
errors, uncertain invalidation or violated containment reserves still fail-stop.
The standalone D4 overflow fixture retains its earlier fail-stop caller contract.

The implemented D5/D6 laboratory policy permits two concurrent grants, one 8-KiB arena and
one IRQ each, plus at most 64 retained grant records. IOMMU tables/commands and
fault records have separate fixed bounds. These limits cover the sole manager
scope across every driver UID, including preparing, retiring and quarantined
resources. General configurable per-UID/group budgets belong to expanding the
manager/policy model, not to this fixed two-device fixture.

## Implementation sequence and acceptance gates

The D stages record the original milestones and their current qualification.
D5/D6 laboratory completion does not authorize physical grants or qualify
arbitrary devices. The table identifies the contracts and remaining physical gate.

| Stage | Deliverable | Gate before proceeding |
| --- | --- | --- |
| D0 | Detailed contracts, checked byte/range helpers and executable lifecycle with simulated publication/completion | Host malformed-input, overflow, rollback, generation and state-transition tests; integration lock/lifetime rules recorded |
| D1 | Implemented MCFG/DMAR/IVRS parsing and general read-only PCI inventory | BIOS/OVMF discovery matches QMP; no config writes; nonzero bus, bridges, multifunction and malformed capability coverage |
| D2 | Implemented resource claims, exclusive BAR probing and uACPI integration; physical handoff still gated | Conflicts rejected; save/restore verified; real root resources/ownership resolved before physical assignment |
| D3 | VT-d and AMD-Vi laboratory qualified | Each backend independently: allowed DMA succeeds; unmapped/wrong-permission/foreign-domain DMA faults and canaries remain intact |
| D4 | VT-d and AMD-Vi MSI/IOAPIC remapping qualified | Source forgery rejected, ordinary timer/keyboard routes still work, overflow/storm tests remain bounded |
| D5 | Grant/ticket, dedicated arenas, revocable user MMIO and userspace EDU service | Owner checks, fork/exec/exit rules, failed-copyout rollback, DMA and IRQ functionality under confinement |
| D6 | Revoke, drain, reset/quarantine and admission accounting | Death during DMA, delayed completion, stale mappings, invalidation timeout, failed reset and exact safe reclamation |
| D7 | Physical Intel and AMD qualification | Both implemented backends pass machine-specific gates; unavailable features explicitly refuse assignment |
| D8 | Implemented reviewed 82574L raw Ethernet service | Reviewed register/reset policy and device-specific containment tests before network-stack integration |

General admission, scoped manager views, boot-owned engines, fixed grant arenas,
local STATUS/ARM, independent cleanup workers and retained completion tokens are
implemented. Preserve their ownership and qualification contracts in the sections
below. Physical handoff, independently delegated managers, advanced PCIe capability
admission and actual-driver performance measurements retain separate gates.

## Validation profiles and limitations

Use the bounded device VM runners and their explicit machine/device profiles.
Use the pinned maintained QEMU fork and sequential two-vCPU KVM runs. The Intel laboratory profile uses:

```text
-machine q35,kernel-irqchip=split
-cpu host,migratable=off -accel kvm -smp 2
-device intel-iommu,intremap=on,eim=on,aw-bits=39,device-iotlb=off
-device edu,dma_mask=0xffffffffffffffff
```

Test 48-bit address width and caching-mode separately. Use the normal GRUB disk
and OVMF runner for UEFI, never direct kernel boot. The AMD profile uses
`-device amd-iommu,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off` with the
corresponding backend. Both backends have laboratory qualification; retain the AMD fault-field and
permission regression tests in the maintained fork. Neither establishes physical isolation. The local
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
- Catalog-group enforcement (including unexposed members), stale epoch rejection,
  manager attenuation and rejection of unenforceable page/command restrictions.
- Posted writes arriving after CPU alias retirement, failed flush/readback and
  late doorbells that would invalidate an earlier idle/reset observation. Where
  QEMU cannot model this, record the coverage gap and require physical validation.
- Queue-full backpressure versus true engine failure, reserved containment
  capacity, attributed grant faults versus lost-attribution unit faults, and
  continued unrelated-grant/fault progress while one device cannot retire.
- Existing BIOS/UEFI console, keyboard, PIT, KPTI/CET/PCID and service regressions.
  Include explicit WAITPKG, masked fallback and single-CPU functional coverage;
  use MWAITX on a supporting AMD host when available.

For reclamation, count descriptors, grant/domain/IRQ objects, pinned pages, IOVA
reservations and translation tables at defined quiescent boundaries. Track
permanently retained kernel infrastructure separately and exactly. Do not tolerate
an unexplained page delta or pretend quarantined memory is reclaimed.

Measure actual-driver submission/completion CPU time, IRQ and syscall cost,
migrations, throughput and latency tails, including unrelated work during revoke.
Keep the direct fixed-queue path free of per-I/O allocation, mapping changes and
invalidation; batch where the device protocol permits. On the N100 use sequential
two-vCPU runs, pin vCPUs to host CPUs 1/2 and helpers to 0/3, verify affinity and
avoid concurrent build/stress work. WAITPKG functional qualification alone is not
performance evidence. Maintain separate functional and performance conclusions.

## Implemented discovery and configuration access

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
formats for one engine are retained separately. The layouts follow Intel VT-d revision 4.0 and
AMD IOMMU revision 3.10
([AMD-authored specification mirror](https://kib.kiev.ua/x86docs/AMD/IOMMU/48882-3.10.pdf)).
IVMD byte extents remain exact;
Any future reserved-memory mapping policy must check outward page rounding. Unknown delimited
records are retained with `understood=false`. Unknown variable IVHD entry types
have no generic stride: retain the enclosing record, mark it incomplete and stop
walking that record. The flag describes structural decoder coverage, **not**
assignment eligibility. Cross-record requester ownership, scope resolution,
reserved-memory policy, engine selection and register capability checks belong
to takeover and engine admission. Discovery itself never programs IOMMU registers.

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

The generic scanner, firmware root adapter, transports and summary contain no
Q35 identity/layout requirement. `kernel/pci/fixture.cpp` is solely the explicit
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

ECAM maps one supervisor NX/UC function page at a time. The scanner and its
transport have one synchronous owner; concurrent control callers require explicit
serialization. The pre-userspace info summary reports validated ACPI identities,
CPU/interrupt/timer topology, firmware tables, per-root access/outcomes, BDF/class/
IDs/capabilities, catalog groups and actual laboratory engine state. Table presence
never implies enabled isolation. Detailed window/cleanup output is debug-level.

## Implemented ACPI platform lifecycle

The pinned uACPI 7.0.0 integration and its two vendor patches are documented in
[the dependency notes](../third_party/uacpi/README.tunix.md). Production C objects
are freestanding and GPR-only. Namespace evaluation runs in ordinary thread
context; the early static-table parser remains independent.

One ordinary kernel thread loads DSDT/SSDT, walks device identities through
`_HID`/`_CID`, checks root `_STA`, evaluates `_SEG`/`_BBN` and decodes `_CRS`.
Missing `_SEG`/`_BBN` default to zero. Evaluation errors, malformed resources,
unsupported descriptor semantics, conflicting root bus ranges and exhausted
limits reject the entire snapshot. Errors are not silently treated as an absent
root. The snapshot holds at most 32 roots, 64 windows per root and 127-character
paths. It preserves memory write/cache/range attributes and distinguishes producer
windows from consumer extents. Fixed, positive-decode, untranslated address
resources are accepted; unsupported translations, dynamic allocation constraints
and other descriptor types fail explicitly. Root status and successful evaluation alone do not
prove device handoff.

`ACPI_RUNTIME` defaults to `ACPI_NAMESPACE`; `ACPI_HARDWARE` defaults to runtime.
Normal boot uses full uACPI: ACPI-mode transition, SCI/global-lock delivery and
namespace `_INI`/`_STA`/`_REG` initialization. Recorded initialization errors reject
publication even if upstream traversal completes. Hardware-profile failure retains
state and stops; freeing interpreter objects cannot undo firmware writes.

`ACPI_RUNTIME=0` selects temporary discovery-only evaluation, with operation-region
access rejected, no `_INI`/SCI/`_OSC`, private table copies and interpreter cleanup
before publication. `ACPI_RUNTIME=1 ACPI_HARDWARE=0` retains that restricted
interpreter for concurrent evaluations. These diagnostic profiles do not establish
physical ownership. AUTO can continue after unsupported/partial discovery; explicit
profiles require complete discovery. Foundational ACPI errors remain fatal.

Runtime allocation charging is atomic and copied-table mapping uses a sleeping
lock. GPE and notification callbacks use separate scheduler-managed workers and preallocated,
IRQ-safe submissions. Callbacks may requeue/free themselves; drains include
transitive work. There is no live interpreter reset API. Failed unpublished
restricted initialization retires workers and interpreter state.

The hardware profile uses live SystemMemory,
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

SCI defaults to level/low and honors explicit MADT interrupt overrides. Routes
are BSP-affine and retain stable callback storage; removal masks and drains
accepted vectors before context release, with fail-stop on uncertain retirement.
Work completion first synchronizes in-flight BSP interrupts. IRQ logging uses a
bounded preallocated ring and ordinary notification worker. The fixed power-button
handler reports events without initiating shutdown. GPE and Notify policy is described below.

FACS reads for the real firmware global lock are tracked live accesses. HPET
observation for AML `_STA` is allowed, with writes still excluded. SystemIO handles
are allocation-free checked extents. AML can sample i8042 status with a single
byte read at port 0x64. Writes, wider accesses overlapping that port, and all
accesses to data port 0x60 remain excluded.
Fixed GAS mappings are prepared before SCI publication, avoiding allocation under
uACPI's register spinlock. Two documented vendor changes preserve SystemMemory
when splitting PM1 event blocks and eagerly map fixed registers; invalid advertised
register mappings fail initialization. See `third_party/uacpi/README.tunix.md`.

AML SystemMemory declarations up to one page retain their mapping or checked
PCI handle until detach. Larger declarations open only the requested field for
each access and release its mapping or handle afterward. This accommodates BIOS
tables describing whole chipset apertures while preserving ownership checks on
each transaction. Firmware ownership reservations retain their normal lifetime.
An extent inside one MCFG function uses the existing PCI callbacks with its
decoded segment/BDF/offset. Partial ECAM overlaps, ambiguous layouts,
cross-function transactions and unsupported PCI widths reject. Ordinary memory
uses the built-in handler. PCI header write restrictions apply equally to these
aliases. `test-acpi-memory-region` checks routing, delegation, bounds and
failed attachment cleanup under ASan/UBSan.

Live SystemMemory mappings preserve each firmware page's write protection and
WB/UC cache policy. Read-only regions can be read without requesting writable
aliases; native AML stores validate every touched page before issuing the access.
Read-protected, allocator, loader, kernel and framebuffer pages remain excluded.
FACS and callers requiring writes retain the strict writable mapping default.
The ACPI runtime mapping test checks a real read-only PTE, matching bytes/cache
policy and retirement alongside two writable aliases.

### Firmware ownership and remapper coordination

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

### Events and remaining physical gates

A root Notify handler is installed before namespace initialization, and runtime
GPE handlers are finalized after root/resource discovery. Notify reports events
without rebinding devices or changing ownership. GPE work executes on ordinary
scheduler-managed workers; hardware fixed-event acknowledgment remains in the bounded IRQ path.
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
- Physical EC/SMM contention, multiple/MMIO controllers and package-form EC GPEs;
  DataTableRegion live views and other unsupported region spaces. The bounded
  port-I/O EC implementation and firmware lifetime rules are documented in
  [ACPI/PCI runtime](acpi-pci-runtime.md).
- Translated/subtractive/dynamic windows, general physical bridge allocation and
  dynamic IRQ-link reassignment. Fixed Memory24/32, reviewed virtual boot
  allocation and assigned PCI INTx links/shared kernel handlers are implemented;
  unknown cases still fail without inferring Q35 values.
- Native hotplug, power/suspend/wake policy and native PCI service ownership. The
  current `_OSC` exchange is query-only with zero requested control.
- General physical driver assignment and proven firmware relinquishment. Unmapping
  an AML region never releases its boot-long reservation. Emulated AMD-Vi coverage
  does not establish physical handoff or hardware qualification.

## Implemented general management (P1–P4)

### P1: catalog and isolation groups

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

Currently capability presence alone sets the unsupported-extension obligation
for ARI/SR-IOV/ATS/PRI/PASID. Distinguishing a reviewed disabled state is planned,
not implemented permission to ignore those flags.

### P2: resource tree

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

Registry nodes are caller-owned and retained while their generation-checked
tokens exist. Siblings must be disjoint within explicit parent windows; memory
and I/O namespaces are global, while bus namespaces are segmented. A parent
cannot be released with live children. Callers serialize mutations; index work
does not allocate or access hardware. Its bounded sibling scans are control-plane
work, outside runtime I/O.

### P3: exclusive acquisition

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
The IOMMU emulator harness remains explicitly limited to two EDU devices and at most two units.

### P4: whole-unit takeover

`TakeoverPlan` resolves every function in a complete discovery epoch through the
copied DMAR/IVRS scopes. It partitions members by hardware unit, retains requester
aliases, checks agreement with the PCI catalog, and refuses unresolved scope,
conflicting/overlapping unit registers,
reserved-memory requirements or stale/incomplete discovery. Multiple segments
and units are represented without assuming a bus-zero root or an IOMMU address.
Current reserved-memory policy is refusal; no RMRR/IVMD identity map is invented.
Unresolved routing, reserved-memory obligations, invalid catalog groups and an
actual requester routed to different units reject the complete plan. After every
function has a checked route and all unit apertures are disjoint, an unsupported
translation capability refuses all units in its PCI segment. Refusal propagates
through shared isolation groups to a fixed point. Such units retain a diagnostic
reason and cannot invoke handoff providers or be consumed. Independently complete
segments remain eligible. This does not admit dormant advanced capabilities or
infer that an unsupported facility is disabled. Multi-unit/segment refusal and
alias closure have sanitizer host coverage. Active VM qualification covers one or
two VT-d or AMD-Vi engines in a single segment; cross-segment refusal remains synthetic coverage.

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
The emulator activation harness completes every planned unit handoff before
enabling either engine, then binds each device by firmware scope and requester
membership. It supports at most two units. The engine retains bounded domain/table
capacity; only the firmware-selected IOAPIC owner installs an IOAPIC bank. PCI-only
units enable interrupt remapping without fabricated IOAPIC entries. SCI delivery
resumes after all required units are enabled and the IOAPIC owner is installed. These are implementation limits,
not facts inferred from a host chipset.

The only active platform/device handoff provider remains the reviewed Q35 emulator
profile. Normal boot and laboratory adapters share `kernel/iommu/q35_handoff.cpp`;
they are not physical-hardware ownership procedures. General physical providers,
firmware-managed DMA handoff and reserved-region policy still require review and
qualification. Both Intel and AMD emulated DMA/remapping backends are exercised;
both backends now have two-engine emulator fixtures.

The resource tree has 4,096 nodes and 2,048 exclusion slots; the acquisition
fixture retains at most eight records. Exhaustion refuses acquisition without
releasing uncertain claims. The BAR helper saves command/all six BAR words,
disables decoding with readback, sizes I/O/32-bit/paired 64-bit BARs and verifies
restoration. Its writer permits 16-bit command writes with BME off and 32-bit BAR
writes, avoiding status W1C bits. ROM probing and arbitrary writes are absent.

The engine has eight non-reused domains, 4-KiB pages and three-level AMD walks.
IOVA apertures default to 2 MiB; attachment may explicitly select 1–8 leaf pages
(2–16 MiB). NVMe selects 8 MiB under its reviewed controller DMA budget. The
arena size is immutable after attachment and never expands through map calls. VT-d selects four-level 48-bit walks when CAP advertises
them, otherwise three-level 39-bit walks; engines supporting neither are refused.
The fourth root retains the same bounded low-IOVA arena and physical-address
limits. Both initial attachment and regrant use the selected context AW/root.
`IOMMU_TEST_INTEL_AW_BITS=39|48` selects the emulator width for laboratory targets;
the runner requires actual selected-walk and DMA/IRQ evidence for every engine.
The checked DMAR structure subset also accepts revision-2 firmware, while unknown
records/revisions remain non-authoritative. Reserved-DMA obligations still refuse
unreviewed handoff. Published infrastructure remains boot-owned. Intel retains one trusted IOAPIC bank
per engine for online CPUs/vectors/trigger modes with exact source validation.
AMD provisions separate tables for distinct IOAPIC requesters and invalidates
the selected source on pin updates. The transition checks every controller
for masked pins and outstanding remote EOIs. AMD directed EOI requires
version 0x20 or newer on every participating controller. The laboratory fixture
exercises one IOAPIC. Non-direct Intel scope paths and destinations above 255
remain unsupported. Completion failures poison admission.

## Implemented general-admission foundation

`kernel/device/admission.cpp` adds the kernel-only policy and group ownership
gate. A lease exposes one selected function and retains exclusive ownership of
its blocked siblings. Fixed policies match device/class/revision and name whole register pages
and reviewed effects. DMA bytes/object counts, IOVA bounds, device access and IRQ
limits can only narrow through manager scope and request. Register permissions
are a complete reviewed profile; this interface accepts no byte-level allowlist
or arbitrary command filter. The current profile supports page-aligned DMA
devices with IRQs; zero-DMA/IRQ profiles and mediated registers are not implemented.

`GroupClaims` binds one immutable complete discovery/catalog epoch and exclusively
reserves every member of the selected group, including blocked siblings. Its
trusted read-only provider must verify every member's firmware/resource ownership,
requester coverage, healthy remapper and reviewed device policy. All members must
resolve to the same pinned engine/epoch. Missing evidence, ambiguous capabilities,
unsupported-extension obligations and unknown obligation bits refuse admission.
The provider is a kernel integration contract, not a userspace assertion path.

One externally serialized index owns each catalog. Caller-owned noncopyable lease
records pin their lifecycle and referenced evidence. Revalidation before final
publication repeats the member checks and rejects engine replacement, stale epochs
or lost delegation. Failure closes the lease but retains group ownership. Release
requires that exact lifecycle to prove both reclamation and safe reuse; backing
reclamation alone does not release a group. The index neither mutates hardware nor
grants reset permission, and it adds no public descriptor ABI.

`make test-device-admission` exercises production policy/group code with the real
catalog builder under ASan/UBSan and compiles it with kernel flags. Coverage
includes multifunction groups, an independently leasable sibling under a larger
reset scope, blocked-member refusal, delegation bounds, stale identity, pending
publication and reclamation without reuse. A topology without enabled ACS merges
the candidates with a kernel-owned bridge and is correctly refused. Provider
evidence in these host tests is synthetic; it does not qualify hardware handoff.

The EDU runtime consumes this gate with the exact revision/class policy in
`kernel/include/kernel/edu_policy.hpp`. Its trusted provider checks successful
acquisition records, live resource tokens and complete BAR extents, immutable
policy limits, consumed whole-unit requester coverage, active interrupt remapping,
and stopped device state. `verify_catalog_path()` rereads function/ancestor
identity, bridge bus routing and PCIe/ACS controls. Candidate and path configuration
claims prevent later AML access; chipset functions retain firmware ownership.
The group is acquired before lease publication, revalidated after copyout and
again before activation, and released only after the bound lifecycle proves reuse.
Quarantine retains group ownership even after process collection.

`tools/pci_group_fixture.py` creates the explicit Q35 test conditions before any
vCPU runs: EDU endpoints sit directly behind separate root ports, whose supported
ACS controls are enabled and read back via QEMU qtest. The temporary PCIEXBAR and
CF8 selector are restored before BIOS/OVMF runs. Firmware then enumerates normally;
the guest receives no invented groups, roots or ownership evidence. No QEMU source
patch is needed for this fixture. The standalone D3/D4 profiles retain their
conventional-bridge alias coverage.

`make -j2 test-device-groups` and `test-device-groups-uefi` each run positive and
ACS-disabled profiles sequentially on two KVM vCPUs. The positive catalog has
three groups and exercises actual userspace DMA/IRQ service operation. The
negative catalog merges the devices with firmware/kernel members and must refuse
both leases without publishing handles or allocating arenas; all refused records
must retire. Normal positive tests never accept that refusal as success. Retained
command, serial, qtest and ACS-readback evidence is under `build/device-user/results`.
The capability-walk refusal test is included in `make test`.

`test-device-multifunction` and `test-device-multifunction-uefi` add a positive
whole-group topology: the two EDU functions occupy one multifunction slot behind
the same ACS-enabled port. Firmware enumerates both functions; the ordinary
catalog groups them, and the ordinary provider verifies both members. Leasing
one function prevents an independent sibling lease without publishing descriptors
or authority. The selected function completes copied/shared service DMA/IRQ;
after retirement, a new grant selects the other function and completes DMA/IRQ
with the former function blocked. Both drivers retire with zero retained grant
and arena charge. This is live coverage of group membership and reuse; no device
reset or new reset policy is asserted.

The public manager ABI selects reviewed policy IDs and immutable catalog
epoch/record IDs. A bounded read-only catalog query returns one candidate at a
time with its group, obligations and fixed policy limits; it publishes no physical
addresses or grant eligibility assertion. SCOPE creates an immutable single-record
manager view. Views cannot widen, enumerate or lease outside their parent scope,
and retain the original manager's incarnation/image binding. Driver authority
still delegates through one-use launch tickets, not inherited manager handles.
The bootstrap's candidate set remains the two trusted EDU provider bindings;
additional policies/providers, independent manager processes and configurable
quotas remain gates. Host limit-attenuation tests do not imply arbitrary DMA/IRQ
limits are exposed through this fixed-profile ABI.

## D5: implemented userspace laboratory adapter

`IOMMU_USER_LAB=1` requires a D4-qualified laboratory profile and remains disabled
by default. It hands init descriptor 3, a one-use bootstrap ticket for a manager
scoped to the two already-qualified EDU requesters. It exposes no pathname, raw
physical mapping, arbitrary PCI configuration, or physical-platform assignment.
Physical qualification remains deferred; the AMD laboratory profile is explicit.

Catalog IDs select candidate EDU devices, but every lease consumes the generic
catalog group gate described above. Independent leases require genuinely separate
observed groups. There is no per-device group bypass; unresolved ownership of any
member refuses the lease. Emulator results still do not qualify physical isolation.

The fixed-width version-3 protocol is in `include/tunix/device.h`. All input fields
not used by an operation must be zero. Bootstrap MANAGER publishes an
incarnation/image-bound manager; LEASE selects an exact epoch/record/policy and
returns supervisor and one-use ticket descriptors. CLAIM binds a private process
space/table and publishes an operating descriptor. PREPARE publishes one IRQ
descriptor in slot 0 and inaccessible MMIO/arena VAs, plus an 8-KiB arena at IOVA
0x1000. The fixed arena is a grant-owned subobject, with no independent descriptor
or lifetime. Its complete description is returned by PREPARE; no separate object
ID/query operation is needed for this single-arena profile. Unused descriptor
slots remain zero. Obsolete protocol versions are rejected before mutation.
ACTIVATE returns only syscall status. STATUS snapshots phase, generation, event
sequence and retained arena bytes. REVOKE closes admission and queues cleanup;
ARM accepts the observed IRQ sequence after the driver clears device status.
The bootstrap ticket's STATUS reports retained grant-record count in `argument`,
charged arena bytes in `bytes`, and consumed runtime fault-record count in
`sequence`. Grant STATUS uses `argument` for a stable reason enum.
The separate CATALOG ioctl starts with epoch/after zero and returns one candidate;
continue with its epoch and record as the next `after` cursor. Record zero marks
the end. A stale epoch returns EAGAIN, unsupported policy ENOTSUP, and a selection
outside a narrowed view EPERM. SCOPE uses the same selector as LEASE and publishes
one manager view after successful copyout. Closing a view does not revoke grants;
the supervising manager process retains that responsibility. Dynamic manifests
and independently delegated manager processes are not implemented.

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
A per-unit controller mutex serializes bounded table/command submission. Controller
objects retain the engine binding, submission/fault locks,
fault IRQ/worker, containment latch and queue-test completion storage. Devices
bind one controller for their boot-long lifetime. A separate group-index mutex
serializes complete-catalog leases before taking a controller submission lock;
cross-controller groups cannot borrow a sibling engine's provider evidence.
Manager identity remains independent of unit health, while lease/activation
admission checks the selected controller. Uncertain containment still closes all
controllers and stops the platform. One-unit profiles retain BIOS/OVMF,
multifunction, queue-pressure and overflow coverage. Two-unit profiles exercise
independent DMA/MSI, queue progress and unit-scoped overflow in a running guest.
Owned completion tokens wait outside the submission mutex, under the affected grant's transition mutex
and Pending enrollment. The boot-long coherent status word is monotonic: fenced
VT-d wait descriptors let a later completion subsume earlier batch markers
without resetting a word still observed by another waiter. Tokens bind their
engine, cannot be copied and are consumed by successful wait; sequence exhaustion
fails rather than recycling an outstanding identity. This ordering follows
[VT-d 4.0 sections 6.5.2.8 and 6.5.2.11](https://cdrdv2-public.intel.com/671081/vt-directed-io-spec.pdf).
AMD COMPLETION_WAIT uses coherent store/fence bits (AMD 3.10 Table 34) and the
same owned-token contract. Both backends submit under the engine-owned mutex
and wait outside it. AMD fault intake rechecks the producer after unmasking,
closing the race where masked event interrupts do not automatically retrigger.

Normal setup checks capacity for its whole batch before publication and leaves
sixteen queue slots reserved for the two grants' five-descriptor containment
batches. Insufficient capacity returns EAGAIN without poisoning the engine.
IRQ publication can wait for normal capacity outside the unit lock; exhausting
that bounded wait revokes only the inactive grant. Invalid queue state or lost
containment reserve still requires fail-stop. The capacity bound must change
with the runtime's grant count or command shapes. Sanitizer host coverage checks
all head/tail wrap positions and normal/containment thresholds. The VM checks simultaneous outstanding markers,
later-before-earlier waits and wrong-engine/consumed-token rejection.

`test-device-queue` and `test-device-queue-uefi` additionally run live pressure
against the real emulated VT-d queue, using the opt-in `IOMMU_QUEUE_TEST=1` image.
After an active driver and a prepared peer synchronize, the host stalls the queue
consumer and reads back that control. Tunix submits 238 valid IEC/wait descriptors
against an unused IRTE; its ordinary activation gate returns EAGAIN twice while
the peer remains PREPARING with its arena charged and IRQ arming denied. The
active driver still completes real DMA/IRQ work. Its revocation submits five
descriptors from the containment reserve. The host checks the unchanged IQH and
exact IQT deltas before resuming consumption; cleanup completes and the peer
successfully retries activation and DMA/IRQ. Three rounds cross ring wraparound
and end with zero grant/arena charge. Diagnostic completion storage remains
boot-owned until acknowledged. No new public control operation or production
queue-pressure trigger is introduced. Serial, command, qtest and per-round
IQH/IQT evidence are retained under `build/device-queue/results`.

Device idle/sanitization and IRQ retirement waits also hold only the affected
grant's transition mutex. Each eligible
device has a preallocated scheduler-managed cleanup worker; a separate migratable
worker drains unit faults under an independent fault mutex. The engine's irreversible uncertainty
latch is atomic so fault intake can run during a command wait.
STATUS reads a short event-lock-protected phase/charge snapshot on the caller's
CPU. ARM uses that same lock to serialize MSI masking/rearming with interrupt
publication, activation and the revoke latch; it cannot enable a revoked source.
REVOKE closes admission without taking the transition mutex. CLAIM also stays
on the caller's CPU; hardware setup/activation and cleanup remain migratable.
Only message-route creation/retirement uses scoped BSP execution. Short shared
register locks serialize bus mastering against unit-fault containment; fault
attribution epochs prevent a stale drain from clearing a newer notification.
No unit mutex is held across command completion or per-device waits. No locks are held while
waiting for exec's CPU-detachment condition. Setup, activation, CPU publication
and retirement retain D0 Pending enrollment until their operations settle.

Descriptor reservation/copyout precedes atomic publication under catalog -> file
table ordering. Final-slot removal closes admission before dropping the table
lock; callbacks queue cleanup afterward. Operation pins cannot resurrect a closed
handle. Operating/IRQ descriptors enforce CLOEXEC even through dup/fcntl;
all device handles reject SCM_RIGHTS. Explicit process-owner counts distinguish
CLONE_VM/FILES sharing from internal pins. Fork is rejected while CPU ownership
remains; same-process workers are supported. Failed exec preserves authority;
successful exec detaches old CPU mappings before publishing the new image.
Cleanup transfers space/process pins away from dying owners and drops them after
CPU retirement, independently of hardware drain.

The IRQ handler disables MSI, coalesces a bounded event and wakes pollers. ARM
rechecks sticky status after enabling MSI. Unit faults mask their interrupt and
wake the ordinary scheduler-managed worker; the worker attributes records before retiring or
reusing a requester. Runtime primary-log overflow contains the whole unit as
described above; uncertain invalidation stops the platform with backing retained.
The basic cleanup waits for EDU idle, wipes its
entire internal 4-KiB DMA buffer, blocks/drains the domain, removes the IRTE and
retires pending APIC delivery. EDU has no qualified FLR; idle/sanitize is its
reviewed normal-reuse procedure. A busy device remains quarantined with its arena
and exclusive lease retained. D6 qualifies adversarial retirement below.

`/usr/libexec/drivers/edu-drv` is a native userspace qualification service. Its single hardware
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
failed CLAIM/PREPARE copyout rollback, descriptor-exhaustion rollback followed by
successful setup with exactly one free descriptor, private CLONE_VM/FILES ownership,
scoped catalog enumeration, stale epoch/policy refusal and immutable view narrowing,
mandatory CLOEXEC, no post-claim fork, zero arenas, generic-copy rejection,
owner-loss retirement and zero retained grant records. They also retain D3/D4
isolation tests and QMP-injected keyboard delivery. They are functional emulator
checks, not physical hardware or performance evidence.

## D6: retirement and quarantine coverage

D6 is qualified for the Intel and AMD Q35 laboratory profiles. It does **not**
qualify a physical reset sequence, arbitrary devices, or recovery from quarantine.
EDU has no qualified FLR: after acknowledged CPU mapping retirement its provider
fences and reads the side-effect-free identity register before observing idle or
sanitizing its whole internal DMA buffer. This orders an earlier posted doorbell
before the idle/drain decision in the reviewed emulator model. A missing readback
never certifies reuse and retains the grant/arena in quarantine. Physical fabrics
and other device readback/reset sequences still need independent qualification.
If the device remains busy beyond the
bounded drain deadline, reset/reuse is unproven and the lease stays QUARANTINED
until reboot. No unsafe reset or early page recycling is substituted.

The runtime now records the first revoke cause (explicit, final operating/ticket
slot, owner loss or attributed fault), with BUSY identifying a failed idle/reuse
procedure, READBACK identifying missing posted-write retirement evidence and
UNIT_FAULT identifying grants retained by whole-unit containment.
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
The posted-write fixture holds one doorbell and its payload for five seconds
while RUN still reads idle. Cleanup's identity read flushes that command; the
runner requires a real flush counter increment, drained DMA and subsequent safe
reuse. A separate missing-readback profile returns an invalid identity, requires
quarantine, and observes the late DMA fail with the original backing retained.

`IOMMU_RETIRE_TEST=1` requires the D5 profile and adds these gates:

| Case | Required evidence |
| --- | --- |
| Explicit revoke and repeated revoke | Terminal state, zero arena bytes, fork permitted after CPU detachment |
| Control during busy drain | STATUS reports REVOKING with charged backing and REVOKE returns within one second during the injected two-second device drain; late ARM refuses |
| Independent device during busy drain | The other device leases/activates, completes bidirectional DMA/IRQ work, triggers an attributed IOMMU fault and retires before the busy peer finishes draining |
| Final operating slot via dup2 replacement | Earlier operating/IRQ duplicate close preserves ACTIVE; final operating slot triggers retirement even with a retained IRQ handle |
| Device descriptor transfer | SCM_RIGHTS rejects the operating handle |
| Owner death during DMA | RUN is observed before exit; cleanup drains and retires the generation |
| Posted doorbell after owner exit | RUN appears idle until readback; actual flush/drain precedes reclamation and safe reuse |
| Missing readback | READBACK quarantine retains backing and the later real DMA is denied |
| Runtime primary fault-log overflow | Both active drivers become UNIT_FAULT quarantines, all 16 KiB remain charged, new leases fail, and userspace plus remapped keyboard input continue |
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
cancelled. Runtime overflow uses the fork's host-only architected PFO/event
injection, with the guest paused for injection/readback. `test-device-unit-containment`
and its UEFI variant require both grant closures and OS progress. D4's separate
overflow profile still checks the backend's conservative caller without a
whole-unit containment adapter.

Run these sequentially, with the runner's fixed two KVM vCPUs:

```
make -j2 test-device-retirement
make -j2 test-device-retirement-uefi
make -j2 test-device-invalidation-timeout
make -j2 test-device-invalidation-timeout-uefi
make -j2 test-device-readback
make -j2 test-device-readback-uefi
make -j2 test-device-unit-containment
make -j2 test-device-unit-containment-uefi
```

## Validation commands and scope

Run VM targets sequentially with two KVM vCPUs and the pinned maintained QEMU
fork. Host tests exercise production parsers/policy helpers under sanitizers;
VM tests exercise firmware/configuration transactions, DMA and IRQ delivery.

| Area | Targets (run BIOS and `-uefi` variants where listed) |
| --- | --- |
| Pure contracts/resources | `test-device-contract`, `test-device-resources`, `test-acpi-resources`, `test-pci-resources` |
| Discovery/catalog/planning | `test-pci`, `test-pci-catalog`, `test-pci-resource-plan`, `test-iommu-scope`, `test-iommu-takeover` |
| Firmware register patches | `test-uacpi-registers` |
| QMP inventory | `test-pci-discovery`, `test-pci-discovery-uefi`, `test-pci-legacy`, `test-pci-pc`, `test-pci-pc-uefi` |
| Restricted AML/runtime | `test-acpi-namespace`, `test-acpi-runtime`, both `-uefi` variants |
| Live regions/events/containment | `test-acpi-hardware`, `test-acpi-storm`, both `-uefi` variants |
| BAR acquisition | `test-pci-acquisition` and `-uefi` |
| VT-d DMA/IR/overflow | `test-iommu`, `test-iommu-interrupts`, `test-iommu-overflow`, all `-uefi` variants |
| Userspace lifetime | D5/D6 commands above, including timeout's intentional failed boot |
| Two-unit runtime | `test-device-multi-unit`, `test-device-multi-queue`, `test-device-multi-overflow`, all `-uefi` variants |

Inventory/acquisition fixtures compare against QMP under no/Intel/AMD firmware;
AMD firmware parsing is not AMD-Vi DMA qualification. Host cases cover nonzero
segments/buses, multiple units/roots, malformed/partial discovery, stale epochs,
claim rollback, requester aliases and retained failure. Namespace injection checks
unsupported methods/resources and transactional rejection. Live ACPI fixtures use
Q35/i440FX as golden examples, never production identity rules.

Include service AUTO, required WAITPKG and masked fallback, plus production
BIOS/OVMF startup and keyboard/display checks when platform integration changes.
A required hardware-wait run must qualify common TSC/CPL3 and record real service
worker hardware attempts with no PAUSE fallback. These are functional checks.
Historical passes and local evidence paths are consolidated in
[historical notes](historical_notes.md#latest-consolidated-device-validation-before-this-cleanup).

## Reviewed userspace hardware authority

The common group gate and its EDU provider now connect the P1–P4 mechanisms to
userspace grants. The [general v1 sequence](device-protection.md#implementation-sequence-and-acceptance-gates)
has functional qualification for the fixed two-EDU VT-d provider. Catalog-scoped
manager views, fixed grant-owned arenas, local
status/ARM, independent device/fault workers, queued completion ownership and
backpressure, EDU posted-write retirement, healthy-unit overflow containment and
segment/group refusal closure
are implemented. The full host suite, BIOS/OVMF group and DMA/IRQ profiles,
adversarial retirement/readback/overflow/timeout profiles, and pinned service
WAITPKG/AUTO/masked-fallback profiles pass. Required WAITPKG records qualified
worker hardware attempts with zero PAUSE fallback; a one-vCPU AUTO check parks
without hardware attempts. The standalone IOMMU laboratory also retains its
synchronous completion and fatal-overflow coverage.

This closes the emulator functional portion, not the physical or performance
acceptance gates. Queue-pressure backpressure, reserved retirement and retry now
have live BIOS/OVMF coverage, as do successful multifunction group exclusion and
alternate-function reuse. Active one- and two-unit execution has VM coverage;
two-segment DMA/IRQ, queue and overflow fixtures also run on both vendors
with BIOS/OVMF, as described below. EDU's deliberately delayed
emulated DMA is not an actual-driver throughput/latency qualification. Pinned
real-driver cost and latency measurements remain with the reviewed hardware
provider/driver work. Additional provider profiles and independent manager delegation
remain separate authority extensions. No grant may bypass unresolved catalog obligations. Device-specific
policies and manager scopes require review when adding providers; the fixed EDU
ABI remains laboratory-only even though it now uses the common admission path.

UINTR/FRED, physical qualification, hotplug, arbitrary BAR
relocation and advanced PCIe translation facilities retain their separate gates.

### Host coverage and two-engine guest qualification

The pure bounds, malformed-table, policy-attenuation and topology tests exercise
the same implementations linked into tunix. Keeping exhaustive synthetic inputs
in host tests does not mean those mechanisms are absent from the guest. The live
profiles exercise actual discovery, resource acquisition, whole-unit handoff,
group ownership, DMA/IRQ, completion and retirement. Broader manager delegation,
physical handoff procedures and disabled advanced-capability admission remain
separate implementation work, not conclusions inferred from the synthetic tests.

Active two-unit VT-d and AMD-Vi execution uses the maintained QEMU fork's explicit
`tunix-split-devfn=24` fixture. It creates independent register apertures, tables,
caches, queues and faults, routes one root-port subtree to the secondary engine,
and emits matching DMAR or IVRS scopes. VT-d retains INCLUDE_ALL on the primary;
AMD emits disjoint per-unit requester scopes. Only the primary owns the IOAPIC. Only the host fixture knows these addresses/port identities;
tunix uses its normal discovery, takeover and requester-resolution paths.
The fixture rejects migration, host assignment and ATS/PASID/scalable profiles;
see `qemu/README.tunix.md`. Arbitrary additional top-level IOMMU instances
remain rejected. This is functional emulator qualification, not physical hardware
qualification of arbitrary physical topologies.

`tools/iommu_test.py --vendor amd --multi-unit --interrupts --userspace` runs the two-engine
BIOS/OVMF guest path. It requires both whole-unit handoffs, real DMA isolation and
MSI delivery, wrong-index rejection, compatibility-message blocking, IOAPIC
migration, and a completion token rejected by the other **live** engine before
successful completion by its owner. Single-unit mode retains the ordered-token
and multifunction regressions. It also rejects attachment and MSI programming
for the other unit's requester before publication, and rejects IOAPIC routes on
the PCI-only unit.

The following targets run sequential two-vCPU KVM tests; each has a `-uefi`
variant using OVMF. `IOMMU_TEST_VENDOR=amd` selects AMD-Vi; Intel is the default:

- `test-device-multi-unit`: ordinary one-unit regression followed by two-unit
  discovery, DMA/MSI isolation, completion ownership and userspace execution.
- `test-device-multi-queue`: three rounds of actual queue pressure on the secondary
  engine. The prepared grant receives retryable EAGAIN with no IRQ activation.
  The primary engine continues DMA/IRQ and completes retirement while the host
  verifies the secondary queue still holds exactly 238 descriptors. Only then
  does the host resume it; the same prepared grant activates, performs DMA/IRQ
  and retires. Repeated leases finish with zero retained grants/arena bytes.
- `test-device-multi-overflow`: two active userspace drivers, then secondary fault
  overflow. Only its grant is revoked/quarantined, retaining one 8-KiB arena and
  one record after all owners exit. The primary grant stays active and performs
  DMA/IRQ, retires, and accepts a fresh grant. New leases on the failed engine
  are rejected while the manager and OS remain usable.

The queue host runner retains both engines' hardware head/tail observations and rejects
missing peer progress, incomplete rounds or inconsistent occupancy. It changes
only the emulator's host fixture controls; tunix performs the real admission,
submission, completion, fault intake and retirement. Queue-pressure hooks remain
behind `IOMMU_QUEUE_TEST=1`; overflow uses `IOMMU_RETIRE_TEST=1`. Normal images do
not include these test workloads. The ordinary queue/overflow profiles keep
same-unit reserved-capacity and unit-wide closure coverage. A stalled invalidation
completion still requires platform fail-stop, even when another unit is healthy.

These results qualify the bounded single-segment Intel and AMD fixtures. Multi-segment
runtime, cross-unit refusal propagation under real advanced-capability topologies,
and physical handoff remain unqualified. Broader manager delegation,
physical providers and less-conservative capability admission remain future
work. The kernel-first [service-role implementation](service-identity.md) now
launches an authenticated EDU instance with a restricted operating handle and
private publication scope. Its role/resource charges survive quarantine. This
uses the same reviewed fixture provider; it does not authorize physical handoff
or broader permissions implicitly.


## First raw NIC provider

The explicit `NIC_LAB=1` path extends the common scoped grant runtime to Intel
82574L queue registers and a dedicated 258-page DMA arena. Device-specific trusted hooks sit
beneath the existing group/acquisition/whole-unit handoff and retirement gates;
userspace owns actual descriptor processing and raw Ethernet I/O. The legacy EDU
manager remains an EDU-only test path. See [the NIC contract](nic.md) for reviewed
MMIO boundaries, signed role budgets, isolated BIOS/OVMF tests and physical gates.
No ARP/IP or higher network layers are part of this implementation.


### Bounded live PCI-segment coverage

The fork's `tunix-secondary-segment=on` profile creates an independent ECAM root
and routes segment 1 to the secondary engine. MCFG, `_SEG` and DMAR/IVRS agree;
segment zero retains the IOAPIC. Both segments contain `01:00.0`, and the guest
uses the complete ECAM catalog for acquisition, command/MSI registers and live
path validation. Resolved-source attachment/MSI APIs check segment and engine
identity before publication; raw requester IDs remain local to an engine.

Run `test-device-segments`, `test-device-segment-queue` and
`test-device-segment-overflow`, plus their `-uefi` variants, sequentially with
`IOMMU_TEST_VENDOR=amd` or `intel`. These exercise real equal-IOVA DMA, private
translations, MSI, independent queue recovery and secondary-only quarantine
while the primary continues and regrants. The runner requires both complete roots
and equal BDF evidence, and retains preboot ACS/BAR readbacks. The host fixture
assigns the hidden root's bridge/EDU BARs before firmware runs; this is not a
kernel resource-allocation implementation. RAM is bounded to 1 GiB and the new
root supports remapped MSI only. Physical handoff, arbitrary segments and groups
spanning multiple engines remain unqualified.

### Message-register and BAR ownership

The grant runtime's `MessageRegisters` helper keeps interrupt destinations in
kernel-owned PCI configuration or MSI-X table mappings. Destination changes require
a masked source and completed remapping setup; arming requires successful register
readback. MSI-X enrollment masks every unused entry and retains whole-function
control. This helper does not confer independent per-queue IRQ capabilities.
Existing EDU/e1000e providers use MSI; the modern virtio path still needs live
provider qualification before becoming an admitted device.

A provider explicitly declares its register BAR index, width, prefetch attribute
and complete extent. Admission checks that exact acquired resource; a high word of
a 64-bit BAR is never a second mapping resource. Notify pages must be disjoint from
common configuration, reset and MSI-X table/PBA pages.

DMA arena publication uses fenced batches of at most 32 pages while bus mastering
is disabled. `DEVICE_DMA_BATCH_PAGES=1|2|4|8|16|32` can qualify smaller transactions
without expanding device authority. A completed partial enrollment can retire
normally; an unacknowledged completion cannot release or reuse backing.
