# Device protection: D0 contract

Status: D0 design and executable policy foundation, with D5/D6 Intel VT-d and AMD-Vi Q35 adapters
qualified within its bounded laboratory scope. The [implementation plan](device-protection.md) records
hardware references, current limits and D0-D8 gates. Physical
qualification remains deferred. D0's pure helpers themselves provide no hardware
authority. `include/tunix/device.h` defines the laboratory descriptor ABI; it does
not freeze the general v1 interface specified here. The opt-in adapter's fixed
manifest, group-admission integration, serialization and admission accounting are
documented in the D5/D6 sections of the plan. Requirements below are normative for
general grants, not claims that those gaps are already implemented.

The initial first-party authorization front end is now the kernel-first
[service-role plan](service-identity.md). Build-authenticated identity is followed
by compiled role profiles and controlled launch. The manager/ticket contracts
below remain applicable to the existing laboratory and future delegation; an
independent policy daemon is not required for initial service grants.

## Architecture and performance boundary

The kernel owns physical resources, requester isolation, address translation,
interrupt destinations and retirement. Initially a compiled kernel role profile
chooses the permitted device policy and authorizes controlled driver launch;
userspace can supervise within that authority. A later trusted manager may
choose and delegate policies within its kernel-issued scope. The driver owns
device-specific queues, register sequencing and completion processing within its grant. Application
requests use the existing authenticated service protocol; a device completion is
not itself a service reply or proof of successful application-level execution.

Submission and completion batches operate on already-mapped DMA memory and
approved MMIO. They need no per-packet kernel RPC, domain mutation, allocation or
global lock. Queue ownership is driver-local; grants do not imply one kernel
thread per queue. Initial IRQ delivery records/coalesces an event and wakes an
ordinary eligible thread. Scheduler donation, UINTR and FRED remain deferred.

Separate three authorities: possession of a handle permits named operations;
the bound process/image permits using it; the grant state permits publication.
All three checks are necessary. A global UID, PCI address, user-provided generation
or successful VFS lookup alone authorizes nothing.

A fixed kernel-reviewed device policy defines the maximum enforceable authority.
Effective rights are its intersection with manager delegation, requested rights
and hardware protections. Manager input can narrow that policy but cannot define
trusted quiescence/reset procedures. Review complete pages, indirect windows and
commands reachable through queues, including external/persistent effects. Deny
restrictions that cannot be enforced with the exposed interface. The IOMMU proves
a memory boundary, not command filtering or bandwidth/latency isolation.

## Identity, ownership and publication

| Object | Identity and owner | Lifetime rule |
| --- | --- | --- |
| Catalog snapshot | Kernel-generated discovery epoch plus opaque record ID | Immutable owning snapshot; paginated enumeration never retains config mappings |
| PCI requester | Segment and decoded requester ID/aliases | Address may recur after removal; discovery identity must change |
| Isolation group | Opaque ID and topology generation | Exclusive lease covers all functions/aliases and peer paths; unresolved coverage denies assignment |
| Reset scope | Explicit affected function/group set | Different from isolation group; all affected owners must be held before reset |
| Grant | Nonzero, boot-unique 64-bit generation | Never recycle or wrap; new assignment creates a new grant object |
| Bound owner | Owning process-incarnation pin plus image epoch | PID reuse and exec cannot resurrect authority |
| Translation unit | Kernel-owned engine epoch and trusted whole-unit handoff | Infrastructure outlives grants; all firmware/kernel requesters remain accounted for |
| Domain | Grant-owned allowed IOVA ledger and backend context | Single translation engine initially; vendor domain IDs are private reusable resources only after retirement |
| DMA object | Grant generation plus object ID | Fixed backing and device permissions; hardware and CPU pins have independent lifetimes |
| MMIO region | Policy region ID, grant generation and mapping enrollment | Revocable VA aliases; never raw physical-memory authority |
| IRQ event | Grant generation, route ID and sequence | Stable storage until handlers, pending delivery and poll subscriptions retire |
| Cleanup record | Kernel worker owns transferred references and charge account | Survives driver/manager exit and zombie collection |

Exhausting an identity space fails admission. Catalog cursors identify snapshots,
not raw pointers or indexes into mutable arrays. Discovery snapshots report
eligibility and a reason, not a guarantee that a later lease will succeed. Lease
rechecks topology generation under ownership serialization. Hotplug is deferred;
unexpected removal invalidates affected grants and does not silently recycle BDFs.

Lease admission consumes the same epoch's catalog group, all members/aliases,
resource claims, firmware handoff, qualified unit and reviewed device policy.
Members kept blocked still belong to the exclusive lease; a conflicting kernel or
firmware owner prevents it. A reset requires ownership of its independently
defined affected set.

The EDU laboratory now consumes the common group gate;
its manager still exposes only the fixed reviewed EDU profile.
Refusal can be narrowed to an independent unit/group only with complete dependency
closure; missing topology/resources remain unresolved, not permission to proceed.
Capability presence is not enabled use, but dormant advanced capabilities remain
rejected until reviewed disabled-state/topology/control evidence permits them.

Domains are exclusive to grants in v1, even for two drivers in one process.
Kernel-owned storage can use the same domain/backing/retirement mechanisms without
a userspace ticket. A future domain-sharing API must explicitly expand the trust
boundary; matching UID is insufficient.

## Handle and control protocol

Use native typed operations behind descriptors. Setup is synchronous in general
v1; hardware that outlives a call retains explicit owned completion state. This
does not require an asynchronous public setup protocol. No new general ABI is
installed by this design. Each request has a version, exact structure size,
operation-specific flags and zero reserved fields. Fixed-width fields have explicit padding; no
kernel pointers or implicit C++ layout crosses the ABI. Unsupported versions,
flags and operations fail before mutation. Snapshot input exactly once through
checked copies; validate lengths/offsets with overflow-safe arithmetic.

| Handle | Allowed actions | Inheritance/delegation |
| --- | --- | --- |
| Manager | Scoped catalog, lease, revoke, status | Bound to manager incarnation/image; inherited copies confer no manager authority |
| Supervisor | Status, poll, request revoke for one lease | Bound to supervising manager; no MMIO or DMA access |
| Claim ticket | Atomic one-use claim | May be inherited through fork/initial exec; all duplicates share one consumption state |
| Operating handle | Prepare resources, activate, status, revoke | Bound to driver incarnation/image; same-process dup allowed; mandatory CLOEXEC |
| DMA subobject | Map/query a dedicated arena by grant-local ID | Grant-owned fixed backing; use a separate owner-bound CLOEXEC FD only if independent CPU references require it |
| IRQ handle | Read event snapshot, arm/ack, poll | Owner-bound, nontransferable and CLOEXEC |

DMA IDs are meaningful only through authorized grant operations; they are not
transferable capabilities. Pollable IRQ descriptors provide an independent wait
interface while route ownership stays with the grant. Internal resource records
do not each need a descriptor. SCM_RIGHTS remains forbidden for device handles.
The current EDU version-3 ABI uses one fixed grant-owned arena: PREPARE returns
its VA/IOVA/size and a single IRQ descriptor. It needs no separate arena ID until
a profile supports multiple arenas, and no DMA descriptor extends its lifetime.
Closing a supervisor reference does not revoke a lease while its manager remains
alive; explicit revoke and
manager death/exec do. An unclaimed lease is cancelled when its last ticket closes
or its manager revokes it. Ticket claim and manager death must serialize; claim
cannot move a lease out of an already-revoking manager's ownership set.

Concrete operations and commit points:

| Operation | Conditions | Commit/result |
| --- | --- | --- |
| Enumerate/query | Scoped manager authority; bounded snapshot budget | Copy a bounded snapshot/page; no hardware writes |
| Lease | Coherent catalog epoch/group and requester closure, reviewed policy within delegated scope, firmware/resource/unit eligibility, compatible reset reservations, quota | Exclusively own all group members; publish supervisor/ticket after successful copyout; hardware-visible preparation is retained if rollback needs retirement |
| Claim | Unconsumed ticket, manager live, private process ownership of address space and file table | Atomically bind incarnation/image, consume ticket and publish operating FD |
| Allocate DMA | Preparing, within direction/size/address policy and quota | Publish fixed object/IOVA reservation; zero memory before CPU access; no active-domain reuse |
| Reserve MMIO | Preparing, reviewed page-level register policy | Publish an inaccessible VA reservation; no device registers accessible yet |
| Create IRQ | Preparing, supported source/route policy | Publish inactive event/route reservation |
| Activate | No pending setup, complete protection/ownership evidence | Freeze resource manifest; complete protection and hardware activation, then eagerly publish CPU mappings and ACTIVE |
| Status/read event | Appropriate handle and owner; retained object | Non-destructive snapshot, including terminal state and loss indicators |
| Revoke | Operating or supervisor authority, or kernel lifecycle/fault action | Atomically close new admission; retain in-flight publication ownership and schedule cleanup; repeat is idempotent |

Use existing per-FD rights as a necessary filter, plus operation-specific handle
policy. A generic IOCTL right does not permit arbitrary command numbers. Rights
attenuation remains attenuation; revocation is a separate state transition.

Creation uses reserved descriptor slots, prepared metadata and retained backing.
Checked copyout precedes final publication. Reserve the ticket/claim transaction
while copying out without holding table/group spinlocks; a concurrent revoke
invalidates the reservation. A failed call may have copied tentative output, but
those numbers confer no authority until success. On failure detach reservations,
release only unpublished resources and preserve charges for anything exposed to
hardware. No callback under the descriptor-table spinlock can allocate or block.

Activation returns status through its return value and later STATUS, not a
fallible output copy after enabling DMA. Before activation commits, EINTR can
leave the prepared grant unchanged. After accepting the activation transaction,
finish to ACTIVE or transfer to REVOKING; do not report a clean retryable rollback
when hardware outcome is uncertain. Close/revoke can cancel publication, but an
already-issued hardware action still needs completion/containment. Revoke itself
does not wait for DMA retirement. Waiting for terminal status uses poll and can be
interrupted without cancelling cleanup. No automatic replay across generations.

### Device operation errors

| Error | What failed |
| --- | --- |
| `EBADF` | Handle lookup |
| `EPERM` | Authority check |
| `EINVAL` | Argument validation |
| `ENOTSUP` | Hardware or policy support |
| `EBUSY` | Ownership or device state conflicts with the request |
| `ENOMEM` | Memory allocation |
| `ENOSPC` | Metadata or IOVA capacity |
| `EFAULT` | Checked copy |
| `EIO` | Terminal hardware failure |

Where the native ABI distinguishes quota exhaustion, preserve that distinction.

Include a stable diagnostic
reason in status for incomplete topology, missing translation/IRQ protection,
firmware ownership, failed drain/reset and quarantine. A busy command queue is
backpressure, not proof of containment failure. Its bounded deadline can escalate.

## Process and VFS integration

Claim must reject pre-existing cross-process CLONE_VM **and** CLONE_FILES sharing.
Internal space/file reference counts include operation pins and are not process
ownership counts. Add explicit process-owner accounting, including unpublished
creation reservations, and serialize claim with new-process creation. After claim,
reject any fork/new-process clone that would inherit the grant or its mappings,
before copying or exposing resources. Ordinary
same-process pthread creation remains allowed. A forked child may claim its ticket
after it has its own space/table. A process that has retired all grants and removed
device regions can fork again; retained inert status references need not forbid it.

Use the existing image/lifecycle serialization boundary, extended to cover claim
and clone, with a short device-ownership membership lock where necessary. Never
hold `tasks_lock` through VM operations or controller RPCs. `execute_image()` must
finish fallible image preparation first; at exec commit it closes device admission,
stops siblings, invalidates old-image authority and retires CPU mappings before
the new image runs. Failed pre-commit exec preserves old authority. Successful
exec does not wait indefinitely for hardware; cleanup owns retained backing.

Publish owner loss at process termination, before generic file/space destruction.
`retire_task()` releases files/space before its BSP PIT cleanup phase;
device cleanup must acquire its own pins before that point. Kernel cleanup
must not retain a process's entire dead address space just to preserve DMA frames.
Break process/grant ownership cycles explicitly on detach; retain an immutable
charge account and identity for diagnostics rather than indefinitely pinning a
zombie after CPU mapping retirement. Manager loss likewise detaches its lease set
to bounded kernel cleanup work before releasing ownership.

Retain the laboratory's separate descriptor-slot ownership bookkeeping for
operating handles, covering install, dup/dup2 target
replacement, table copy/destruction, close and CLOEXEC. Taking an operation pin
does not increment this count. Final slot removal irrevocably closes operating
admission with an atomic closing latch before releasing table serialization;
cleanup is deferred until after unlocking. Close never acquires the group lock
under the file-table lock. Final grant/FD publication may take the short grant
state lock followed by the file-table lock; ordinary lookup drops the table lock
before grant admission. Publication checks the closing latch, owner/image and
transaction before making an FD live. A stale operation pin cannot duplicate a
handle back into life. Device policy forbids clearing mandatory CLOEXEC and bypass
through inherited/shared tables; generic descriptor APIs must enforce it, not
just device syscalls.

## Activation and retirement transactions

The pure `Lifecycle` helper in `kernel/include/kernel/device_contract.hpp` records
PREPARING, ACTIVATING, ACTIVE, REVOKING, QUARANTINED, RETIRED and FAILED. It is
caller-serialized, allocation-free and has no hardware side effects. It never
accepts user-origin evidence. Adapters must establish every evidence bit from real
operations before calling it. Tests validate the policy, not device behavior.

Use one sleeping transition mutex per grant for setup/activation/cleanup and an
atomic revoke latch for immediate admission closure. Do not add asynchronous
transactions to work that finishes under that mutex. Every operation whose
publication/completion can outlive its caller still needs owned enrollment;
synchronous API shape does not make hardware synchronous.

Every asynchronous result carries `(grant generation, transition serial)`, owns a
reference and identifies a specific issued operation. Backend queue tickets also
carry engine epoch and command sequence: a recycled queue slot is not an identity.
Retain each `Pending` object's storage until all callbacks using it are resolved;
do not reuse it merely because a waiting syscall returned.

A fresh activation, revoke
or recovery transaction gets a fresh serial. Late completion of an old command
cannot activate a revoked grant, clear a newer failure or release newer backing.
Serial exhaustion fails closed. Retired grants never return to PREPARING; regrant
creates a new generation after group-level reuse checks.

`Pending` enrollment covers both user control work and backend command batches.
Finish it only when no further publication can escape that operation: hardware
completion/cancellation and retained callbacks must be accounted for. Revocation
invalidates its publication permission but does not remove its lifetime pin.
Retirement certificates cannot be recorded with pending operations. Enrolling
new retirement work clears earlier certificates; the adapter gathers final facts
after its complete cleanup batch. A publication permission check is not a lock
lease across hardware/VM work; the enrolled operation closes that lifetime gap.

### Hardware publication and activation

Before **any** device-visible preparation write, mark hardware publication.
Timeout after a write may mean it took effect. Preparing blocked tables in private
RAM is reversible; publishing a context, programming a route or changing device
configuration crosses the publication boundary. Even partial activation failure
therefore enters retirement, not ordinary object destruction.

Activation requires immutable evidence of complete requester/alias coverage,
exclusive ownership, reserved resources, preallocated cleanup, known firmware
takeover state, safe initial device quiescence, fixed DMA mappings with visible
translations, protected interrupts and enrolled CPU regions. Set ACTIVATING only
after setup operations drain. No new setup is admitted. Device faults never
populate mappings.

Eager PTE publication occurs only after protection and hardware
activation are complete, under the publication/revoke interlock. Once any user
PTE is visible, assume hostile device access even if the activation syscall has
not returned. Requests cannot race ahead via a pre-activation BAR mapping. The
grant cannot transfer authority to a new process during activation. Trusted
preparation that uses DMA itself has separate protection and retirement ownership.

### Revocation and proof of retirement

Revoke closes admission synchronously, then cleanup establishes independent facts:

| Evidence | Meaning |
| --- | --- |
| Operations drained | Every enrolled control/mapping transaction has completed or rolled back; no future publication remains possible |
| CPU access retired | All MMIO/DMA aliases are inaccessible, faults never repopulate them, required shootdowns acknowledged; this alone does not drain posted writes |
| IRQ references retired | Interrupt delivery blocked, entry-cache retirement complete, late handler references retired |
| Requesters blocked | All affected requesters/aliases can no longer obtain access to old backing |
| Translations retired | Context/IOTLB/device caches as applicable no longer reference retired mappings/tables |
| DMA drained | Previously accepted transactions cannot still touch released backing; proof accounts for submissions caused by previously posted CPU writes |
| Device reusable | Old queues/configuration sanitized within exclusively held reset scope; late old control writes cannot invalidate that proof |

Backing reclamation requires the first six facts for a hardware-published grant.
Device regrant additionally requires the seventh. Hardware-invisible rollback
still drains enrolled operations and CPU/IRQ references. These are kernel
certificates, not driver-reported completion or a generic queue-empty observation.
After CPU alias retirement, the trusted provider must establish device-submission
retirement through its reviewed flush/readback, stop and drain sequence. It must
cover writes issued by all former CPUs, choose safe readback targets and preserve
the necessary trusted kernel mappings/claims.

CPU fences, shootdowns, BME clear
and arbitrary register reads do not universally drain posted PCI writes. A failed
readback or removal leaves evidence missing. Final DMA-drained/reuse certificates
must not rely on an idle observation that an old doorbell can invalidate.
This is a provider obligation beneath the existing evidence fields, not a new
user assertion, public phase or implemented guarantee in the pure helper.

Vendor command completion alone does not certify device quiescence. Retained CPU
buffer references can outlive device-pin removal; account them until their final
release. RETIRED permits reclamation, it does not itself free memory or quota.
If it lacks device-reuse proof, the group remains unavailable even after backing
is freed. Later reset qualification is a separate group-maintenance transaction
with its own generation; it cannot mutate a retired grant's certificate. A
quarantined grant instead retains its backing through a fresh recovery attempt.

QUARANTINED means isolation is established but safe retirement/reuse remains
unproven. Keep all potentially reachable resources charged. Recovery starts a new
transaction and re-establishes all certificates. If isolation itself fails, use a
proven upstream containment path or stop the platform; FAILED is not safe release.
Fault reports after retirement must resolve to retained route/domain generations,
never an unpinned numeric-ID lookup that could blame a new owner.

## VM admission, locking and memory ordering

V1 has no device fault-time admission path. Prepare all backing and inaccessible
VA reservations synchronously, then eagerly install fixed PTEs during activation.
Device-region faults fail; generic checked-copy, futex, COW and protection paths
must not reinterpret device mappings as ordinary RAM.

Publication and revoke still need a precise interlock:

1. Hold the per-grant transition mutex, pin grant/space/quota and verify owner,
   image and open admission. Prepare metadata before taking short state locks.
2. Under exclusive VM topology, recheck the revoke latch and region identity;
   link reservations into the complete alias set before any PTE can be visible.
   PTE publication and removal use the same VM serialization.
3. The revoke latch closes new admission without waiting for the transition
   mutex. An already-admitted publisher may finish a bounded step; its resources
   remain owned until linked or undone. It must recheck before committing ACTIVE
   or returning new authority. Revocation cannot lose track of a visible alias.
4. Cleanup acquires transition ownership, marks regions dead, removes every alias
   and waits for acknowledged shootdowns before certifying CPU retirement.
   Outstanding asynchronous work retains its enrollment until it cannot publish.

A sleeping transition mutex may span checked copies, VM operations and bounded
hardware waits. This is distinct from short state/catalog locks. The revoke
latch, IRQ/fault intake and command-completion publication never need that mutex;
a callback needed to finish a waited operation must not acquire it. If draining
work requires another transition owner, drop the mutex with owned enrollment and
revalidate the transition when reacquiring. Never wait for device work or enrolled
operations while holding a spinlock, VM topology lock or page-domain lock. VM's
own acknowledged shootdown sequence retains its existing serialization rules.

The lock graph is transition mutex -> short state/catalog **or** VM topology ->
page-domain -> frame, with no short state/catalog lock held across entry into VM.
FD commit keeps short state/catalog -> file table; lookup drops file table before
device admission. Completion bookkeeping uses only short unit locks. Multi-group
ownership/reset reservations use stable ID order, roll back incomplete acquisition
and do hardware work without retaining a chain of group locks. Slow transitions
and unit failure fanout hold owning records, not global locks across waits.

STATUS and IRQ ARM/ack use retained owner/image-checked objects and short local
state locks, outside the sleeping transition mutex. STATUS includes the revoke
latch, so pending cleanup cannot make a closed grant appear active. ARM serializes its final
latch/state check, unmask and recheck against revoke's source masking so a late
operation cannot re-enable delivery. Use BSP/controller affinity only when the
controller requires it; no unconditional migration for recurring event operations.
Unit locks protect bounded command submission/completion metadata; waits for
device idle, reset, command completion or IRQ retirement occur outside them.
Keep fault intake/containment runnable while any individual cleanup is blocked.

Acquire/release orders metadata publication. Backend cache maintenance and device
barriers separately order table/MMIO visibility; C++ atomics are not a substitute.
Firmware/config/MMIO reads use width-specific accessors, never ordinary RAM copy
helpers. Fault handlers and event delivery perform no allocation, blocking or
synchronous VM/controller calls. IRQ notifications occur after releasing state
locks, following existing wait/poll enrollment conventions.

## DMA, resources and backend protocol

The initial resource manifest contains requester set, policy regions, DMA objects,
IOVA leases, IRQ routes, quotas and backend capabilities. Freeze it at activation.
Dedicated coherent DMA objects have page-aligned size and explicit device-read,
device-write or bidirectional permissions. An IOVA is an address, not authority
or a physical frame number. Reserve disjoint IOVA ranges including guards where
policy requires; honor device address masks and exclude interrupt/MMIO apertures.
No arbitrary user buffers, COW, shared-service pools, executable pages, active
unregister, live remap or page reuse enter v1 domains. CPU unmap never removes a
device pin. Future dynamic registration requires a separate stale-IOVA contract.

Resource claims form a hierarchy: host/bridge aperture parents may contain BAR
children; sibling conflict and incompatible cache aliases fail. Boot firmware,
RAM, framebuffer and device exclusions precede allocator publication. Discovery
does not write config space. Unknown BAR extents remain unknown until exclusive
probing; discovery success never implicitly authorizes bus mastering.

Keep a small internal backend interface selected at engine discovery, implemented
with vendor dispatch or an operations table as needed. It exposes capability
query, blocked-domain preparation, inactive mapping, requester
attachment, IRQ installation, invalidation submission, completion observation,
containment and fault retrieval. It returns opaque command tickets and explicit
unsupported/error states. Hardware layouts stay vendor-private; no Intel domain,
queue descriptor or drain bit leaks into the user protocol or common lifecycle.

| Common obligation | Intel VT-d implementation | AMD-Vi implementation |
| --- | --- | --- |
| Firmware coverage | DMAR units, scopes, reserved ranges | IVRS units, device entries/aliases, memory restrictions |
| Requester translation | Root/context and second-level page tables | Device table and I/O page tables |
| Command visibility | Intel-defined publication and invalidations | AMD-defined publication and invalidations |
| Completion | Intel queue/register completion and applicable drain guarantees | AMD command/completion and applicable guarantees |
| Interrupt protection | Intel remap/source-validation entries | AMD interrupt-remapping/source-validation entries |
| Faults | Intel fault reporting and bounded recovery | AMD event reporting and bounded recovery |

Both backends must prove the common postconditions using their own specification;
one may not emulate an unsupported guarantee with a successful no-op. Both VT-d
and AMD-Vi have D3–D6 laboratory qualification, including their independent
completion and MSI/IOAPIC remapping protocols. Emulated IOMMU behavior is
independent of host CPU vendor; an Intel result never substitutes for AMD
coverage. See [AMD qualification](amd-validation.md) and the current
[coverage matrix](device-protection.md#host-coverage-and-two-engine-guest-qualification).
D7 qualifies real machines separately. The abstract D0 state machine alone is
not evidence for a backend register sequence; retain backend-specific tests and
pinned vendor manual revisions.

Command queue space is bounded and admission-controlled. Full means backpressure,
not engine poisoning. Reserve containment capacity and completion storage before
hardware publication; ordinary mapping work cannot consume them. Wake submitters on
completion. Poll briefly where justified, then use ordinary bounded waits.
Completion timeout closes affected transition/unit admission until containment or
recovery establishes safety. Reserved slots cannot repair a stalled engine;
deadline expiry requires escalation.

Timeouts never release DMA memory speculatively.
Do not hide an outstanding hardware command by finishing its enrollment merely
because a caller stopped waiting. If the engine cannot cancel/drain it, retain
the ownership and escalate containment; a timeout is not a completion callback.
Unit takeover includes all firmware/kernel-owned requesters and IOAPIC sources.
Unresolved active firmware use leaves that unit unavailable for assignment.

| Fault evidence | Containment and recovery |
| --- | --- |
| Fault attributed to a grant, containment working | Revoke the affected grant. |
| Lost attribution, overflow or uncertain unit state | Close all affected grants, including kernel and firmware users where applicable. Use unit-wide or qualified upstream containment. Keep translation effective against bypass DMA and retain backing and command ownership while retirement is uncertain. |
| Runtime primary-log overflow | Close the whole unit, keep translation active and quarantine its grants. The OS can continue. |
| Reliable containment unavailable | Stop the platform. Other fault errors, unknown source ownership and uncertain completion still fail-stop. |

Bound storage, work and logging independently of driver behavior. Continue
fault intake while slow grant cleanup waits. The laboratory checks batch
capacity before mutation and reserves cleanup slots. Unit recovery, broader
providers and physical containment still need qualification.

## Event protocol and scaling

IRQ status is a non-destructive `(grant, route, produced sequence, flags)`
snapshot. The sequence counts notifications. Inspect the device queue to
count completed descriptors. Multiple workers can poll a route. One
designated consumer drains the queue and acknowledges the observed sequence.

- A stale acknowledgement cannot clear a newer event. Failed copyout leaves
  the event intact.
- Sequence exhaustion stops the route. Terminal state stays visible to poll.
- Each adapter defines masking, draining, rearming and rechecking together.
  MSI without per-vector masking needs different handling from a level source.

For a kernel-owned MSI-X route, a provider can opt into queue edges when
device queues and configuration state persist until read. VirtIO GPU uses
this for its shared display and completion vector. Following
[VirtIO 1.2 §4.1.4.5.2](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html),
the queue interrupt skips the legacy ISR read. The grant's event lock
orders each edge with the owner's acknowledgement.

| Event | Delivery |
| --- | --- |
| First edge | Publish a sequence and wake the owner. Leave the route enabled. |
| Another edge before ack | Remember one more scan and mask only this vector. Further completions stay in the queue. |
| Ack with a scan owed | Publish the next sequence before unmasking. The PCI pending bit covers changes while masked. |
| Failed vector readback or sequence exhaustion | Mask the source, keep the event readable and return an error on rearm. |
| Revoke | Close rearm admission. Retirement still masks the full source and waits for IRQ retirement. |

Scale by group, translation engine and IRQ queue, not one runtime global lock.
Allow per-queue CPU affinity hints under existing scheduler/controller rules.
Allocate metadata and domain/page-table storage during setup, preferably near the
servicing CPU when future NUMA policy exists. NUMA, huge I/O pages, multi-engine
groups, ATS/PRI/PASID/SVA, SR-IOV/ARI assignment, PCI hotplug/power management and
shared domains are explicit later capability additions; unknown support denies
assignment rather than silently weakening isolation.

Charge grants, pinned bytes, DMA/region/IRQ objects, IOVA reservations, translation
tables, command tickets and fault storage. Apply global, creator-account and
group limits to preparing/active/retiring/quarantined resources. Ownership transfer
to cleanup does not move charges to an unlimited kernel account. Reserve bounded
cleanup memory before hardware publication. Batched reservations acquire charge
accounts in a fixed order and roll back partial reservations before publication.
Limits are policy/configuration, not ABI array sizes. Diagnostics use bounded
per-unit/per-grant counters and rate-limited records; no global timestamp update
or formatted logging in hard IRQs.

## D0 executable coverage and next gates

`make test-device-contract` exercises the actual pure lifecycle and checked byte/
range helpers with ASan/UBSan. Tests cover truncated records and overflow,
transactional cursor failure, missing activation/retirement evidence, owner-loss
during activation, stale completion, pending publication during revoke,
quarantine/recovery, failed containment, invalid/cross-grant identities, transition
serial exhaustion and
reclamation versus reuse. A simulated publication ledger checks external resource
effects across these interleavings. Kernel compilation/check-gpr covers the same
implementation; no test claims DMA or vendor-backend execution.

The production parsers, resource/acquisition protocols, VT-d engine and D5/D6
adapter have separate host/VM coverage described in [device protection](device-protection.md).
`device_admission.hpp` adds fixed policy bounds and externally serialized
whole-group ownership. `make test-device-admission` tests admission/revalidation
against the production catalog builder with synthetic trusted evidence. The EDU
adapter connects its lease path to the general group index using real acquisition,
resource, requester and live configuration evidence.

Manager catalog queries and
immutable single-record views consume exact epoch/record/policy selectors;
independent manager-process delegation and additional physical providers remain gates.
Passing this pure model cannot substitute for VFS/VM/IRQ integration or hardware
retirement evidence. General grant policy, physical qualification and AMD-Vi
completion remain explicit gates.

## Userspace driver IRQ API

```cpp
long handle = irq_bind(TU_DEVICE_PIT, 0);
tunix_irq_event event;
irq_wait(handle, &event);
// Drain device work and clear a level-triggered interrupt condition here.
irq_ack(handle, event.sequence);
irq_unbind(handle);
```

Init receives the bootstrap PIT capability; descendants inherit the grant.
Binding grants exclusive process ownership of its firmware-resolved IRQ0 source,
not an arbitrary IDT vector. Mediated device_write8/device_read8 allow only ports
0x40..0x43 and only to the current owner. This provides a concrete driver without
granting IOPL or privileged controller ports. General hardware delegation remains gated.
Firmware-driven PCI discovery and
the separate opt-in VT-d/EDU grant runtime are described in
[device protection](device-protection.md); this PIT ABI does not confer their
authority. The delivered IPC subset is documented in [IPC](ipc.md).

The hard IRQ masks the source before APIC EOI and publishes an allocation-free
sequence notification. A normal preemptible userspace thread services the device.
Events coalesce; the sequence identifies notifications, not individual device
requests. Repeated waits may observe the same outstanding sequence until ack.
The driver must drain work before ack, particularly for edge-triggered devices.
An acknowledgement must match the currently delivered sequence; stale handles
and acknowledgements are rejected. A binding uses stable kernel storage with a
generation and owner PID. Fork never copies active binding ownership.

Unbind/owner exit masks and drains the route before discarding callback ownership.
Route/vector reservations survive as safe late-delivery tombstones and can be
reused for the same source after retirement. The existing BSP-only routing control
plane is preserved by temporary thread affinity; IRQ delivery itself does not
allocate, block or perform synchronous RPCs.
