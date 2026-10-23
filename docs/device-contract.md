# Device protection: D0 contract

Status: D0 design and executable policy foundation, with a D5/D6 Intel/Q35 adapter
qualified on 2026-10-22. The [implementation plan](device-protection.md) records
hardware references, current limits and D0-D8 gates. AMD-Vi completion and physical
qualification remain deferred. D0's pure helpers themselves provide no hardware
authority. `include/tunix/device.h` now defines the native descriptor ABI; the
opt-in adapter's fixed manifest, control serialization and admission accounting
are documented in the D5/D6 sections of the plan.

## Architecture and performance boundary

The kernel owns physical resources, requester isolation, address translation,
interrupt destinations and retirement. A trusted manager chooses a device policy,
launches a driver and supervises failure. The driver owns device-specific queues,
register sequencing and completion processing within its grant. Application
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

## Identity, ownership and publication

| Object | Identity and owner | Lifetime rule |
| --- | --- | --- |
| Catalog snapshot | Kernel-generated discovery epoch plus opaque record ID | Immutable owning snapshot; paginated enumeration never retains config mappings |
| PCI requester | Segment and decoded requester ID/aliases | Address may recur after removal; discovery identity must change |
| Isolation group | Opaque ID and topology generation | Exclusive lease covers all functions/aliases and peer paths; unresolved coverage denies assignment |
| Reset scope | Explicit affected function/group set | Different from isolation group; all affected owners must be held before reset |
| Grant | Nonzero, boot-unique 64-bit generation | Never recycle or wrap; new assignment creates a new grant object |
| Bound owner | Owning process-incarnation pin plus image epoch | PID reuse and exec cannot resurrect authority |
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

Domains are exclusive to grants in v1, even for two drivers in one process.
Kernel-owned storage can use the same domain/backing/retirement mechanisms without
a userspace ticket. A future domain-sharing API must explicitly expand the trust
boundary; matching UID is insufficient.

## Handle and control protocol

Use native typed operations behind descriptors, not a privileged userspace RPC
server that performs arbitrary config writes. No new public ABI is installed in
D0. Each future request has a version, exact structure size, operation-specific
flags and zero reserved fields. Fixed-width fields have explicit padding; no
kernel pointers or implicit C++ layout crosses the ABI. Unsupported versions,
flags and operations fail before mutation. Snapshot input exactly once through
checked copies; validate lengths/offsets with overflow-safe arithmetic.

| Handle | Allowed actions | Inheritance/delegation |
| --- | --- | --- |
| Manager | Scoped catalog, lease, revoke, status | Bound to manager incarnation/image; inherited copies confer no manager authority |
| Supervisor | Status, poll, request revoke for one lease | Bound to supervising manager; no MMIO or DMA access |
| Claim ticket | Atomic one-use claim | May be inherited through fork/initial exec; all duplicates share one consumption state |
| Operating handle | Prepare resources, activate, status, revoke | Bound to driver incarnation/image; same-process dup allowed; mandatory CLOEXEC |
| DMA handle | Map/query its dedicated arena | Owner-bound, nontransferable and CLOEXEC; close alone does not unpin device backing |
| IRQ handle | Read event snapshot, arm/ack, poll | Owner-bound, nontransferable and CLOEXEC |

SCM_RIGHTS remains forbidden for these handles. Closing a supervisor reference
does not revoke a lease while its manager remains alive; explicit revoke and
manager death/exec do. An unclaimed lease is cancelled when its last ticket closes
or its manager revokes it. Ticket claim and manager death must serialize; claim
cannot move a lease out of an already-revoking manager's ownership set.

Concrete operations and commit points:

| Operation | Conditions | Commit/result |
| --- | --- | --- |
| Enumerate/query | Scoped manager authority; bounded snapshot budget | Copy a bounded snapshot/page; no hardware writes |
| Lease | Complete topology/resource eligibility, exclusive group and compatible reset reservations, quota | Publish supervisor/ticket only after successful copyout; hardware-visible preparation is retained if rollback needs retirement |
| Claim | Unconsumed ticket, manager live, private process ownership of address space and file table | Atomically bind incarnation/image, consume ticket and publish operating FD |
| Allocate DMA | Preparing, within direction/size/address policy and quota | Publish fixed object/IOVA reservation; zero memory before CPU access; no active-domain reuse |
| Reserve MMIO | Preparing, reviewed page-level register policy | Publish an inaccessible VA reservation; no device registers accessible yet |
| Create IRQ | Preparing, supported source/route policy | Publish inactive event/route reservation |
| Activate | No pending setup, complete protection/ownership evidence | Freeze resource manifest; complete backend setup, then enable DMA and publish ACTIVE |
| Status/read event | Appropriate handle and owner; retained object | Non-destructive snapshot, including terminal state and loss indicators |
| Revoke | Operating or supervisor authority, or kernel lifecycle/fault action | Atomically stop new publication; schedule owning cleanup; repeat is idempotent |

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

Error categories map to native errno at D5: EBADF missing handle; EPERM wrong
authority; EINVAL malformed arguments; ENOTSUP unsupported hardware/policy;
EBUSY incompatible ownership/state; ENOMEM allocation; ENOSPC bounded metadata or
IOVA capacity; quota exhaustion reported distinctly where the native ABI permits;
EFAULT checked copy; EIO terminal hardware failure. Include a stable diagnostic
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
`retire_task()` currently releases files/space before its BSP PIT cleanup phase;
new device cleanup must acquire its own pins before that point. Kernel cleanup
must not retain a process's entire dead address space just to preserve DMA frames.
Break process/grant ownership cycles explicitly on detach; retain an immutable
charge account and identity for diagnostics rather than indefinitely pinning a
zombie after CPU mapping retirement. Manager loss likewise detaches its lease set
to bounded kernel cleanup work before releasing ownership.

VFS currently counts all file references together. Add separate descriptor-slot
ownership bookkeeping for operating handles, covering install, dup/dup2 target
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

Every asynchronous result carries `(grant generation, transition serial)`, owns a
reference and identifies a specific issued operation. Backend queue tickets also
carry engine epoch and command sequence: a recycled queue slot is not an identity.
Retain each `Pending` object's storage until all callbacks using it are resolved;
do not reuse it merely because a waiting syscall returned. A fresh activation, revoke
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

Before **any** device-visible preparation write, mark hardware publication.
Timeout after a write may mean it took effect. Preparing blocked tables in private
RAM is reversible; publishing a context, programming a route or changing device
configuration crosses the publication boundary. Even partial activation failure
therefore enters retirement, not ordinary object destruction.

Activation requires immutable evidence of complete requester/alias coverage,
exclusive ownership, reserved resources, preallocated cleanup, known firmware
takeover state, safe initial device quiescence, fixed DMA mappings with visible
translations, protected interrupts and enrolled CPU regions. Set ACTIVATING only
after setup operations drain. No new setup is admitted. MMIO faults are denied
until ACTIVE, after all protection and bus-master enable complete. Requests cannot
race ahead via a pre-activation BAR mapping. The grant cannot transfer authority
to a newly created process while activation is in progress.

Revoke closes admission synchronously, then cleanup establishes independent facts:

| Evidence | Meaning |
| --- | --- |
| Operations drained | Every enrolled control/mapping transaction has completed or rolled back; no future publication remains possible |
| CPU access retired | All MMIO/DMA aliases are inaccessible, faults cannot repopulate them, required shootdowns acknowledged |
| IRQ references retired | Interrupt delivery blocked, entry-cache retirement complete, late handler references retired |
| Requesters blocked | All affected requesters/aliases can no longer obtain access to old backing |
| Translations retired | Context/IOTLB/device caches as applicable no longer reference retired mappings/tables |
| DMA drained | Previously accepted transactions cannot still touch released backing; backend/device-specific proof |
| Device reusable | Old device queue/configuration state sanitized within exclusively held reset scope |

Backing reclamation requires the first six facts for a hardware-published grant.
Device regrant additionally requires the seventh. Hardware-invisible rollback
still drains enrolled operations and CPU/IRQ references. These are kernel
certificates, not driver-reported completion or a generic queue-empty observation.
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

Two-phase mapping must close the check-then-publish race:

1. Prepare metadata outside locks; enroll an owning pending operation under the
   grant lock while admission is open. This pins grant, space and quota.
2. Drop the grant lock. Under exclusive space topology, insert the region or
   observe revocation and roll back. Every prepared region has an atomic dead
   gate; publication checks it under the same VM serialization used by removal.
3. Finish the enrollment only after the mapping is linked to the grant's complete
   alias set or fully undone. Do not drop the last operation pin before this point.
4. Revoke closes enrollment, marks its mappings dead and waits for enrolled work
   to settle **without holding VM or grant locks**. It then traverses the complete
   alias set, removes mappings and waits for shootdown acknowledgements.

A publisher that won the race may briefly finish while revoke is pending; cleanup
must include it before certifying CPU retirement. Once REVOKING is visible no new
fault admission succeeds. Faults already enrolled follow the same drain rule.
This protocol avoids requiring a grant lock underneath topology/page locks.

A fault first pins the special backing under topology, drops that lease, enrolls
with the grant, then reacquires topology and verifies that address, region identity,
backing and permissions still match. Changed topology rolls the operation back;
no raw region pointer survives the gap without an owning pin. DMA arenas are
populated during preparation, keeping this admission machinery off normal queue
accesses. Device MMIO is never accepted by generic checked-copy or futex paths.

Lock boundaries: short catalog locks publish immutable snapshots; group locks
serialize state only; VM uses existing topology -> page-domain -> frame order;
per-engine queue locks serialize bounded submissions; IRQ state locks protect
bounded event counters. No group lock spans VM, BSP calls, backend waits or checked
copyout. A transition owns an explicit token while locks are dropped; state/serial
revalidation determines whether its result may publish. Multi-group reset obtains
reservations in stable ID order, rolls back incomplete acquisition and performs
hardware operations without retaining a lock chain. A unit failure fans out to
all its grants through owning work records, not a global scan under an IRQ lock.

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

Use a small internal backend operations table selected at engine discovery. It
exposes capability query, blocked-domain preparation, inactive mapping, requester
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
one may not emulate an unsupported guarantee with a successful no-op. D3 includes
both emulated engines, independent of host CPU vendor. The 2026-10-22 user-approved
sequencing amendment defers AMD-Vi completion/qualification to a later system and
allows D3-D6 to proceed with VT-d tested. Keep AMD code and failing emulator
evidence explicitly unqualified; never substitute an Intel result for AMD coverage.
D4's AMD interrupt-remapping path is likewise deferred. D7 qualifies real machines
separately. The abstract completion state machine in
D0 is not an implemented or validated Intel/AMD register sequence. Pin vendor
manual revisions when implementing the corresponding backend.

Command queue space is bounded and admission-controlled. Reserve containment
capacity that ordinary mapping work cannot consume; wake blocked submitters on
completion. Poll briefly where justified, then use ordinary bounded waits.
Completion timeout poisons the affected transition/unit until containment or
recovery establishes safety. Timeouts never release DMA memory speculatively.
Do not hide an outstanding hardware command by finishing its enrollment merely
because a caller stopped waiting. If the engine cannot cancel/drain it, retain
the ownership and escalate containment; a timeout is not a completion callback.
Unit takeover includes all firmware/kernel-owned requesters and IOAPIC sources.
Unresolved active firmware use leaves that unit unavailable for assignment.

## Event protocol and scaling

IRQ status is a non-destructive `(grant, route, produced sequence, flags)` snapshot.
Sequence counts notifications, not completed device descriptors. Multiple workers
may poll, but one driver-designated queue consumer owns arm/ack for a route.
`ack(observed_sequence)` cannot acknowledge a newer event or clear pending work
that arrived after the snapshot. At D4 define source masking, device queue drain,
arm and recheck as one reviewed device-specific protocol. MSI without per-vector
masking must not inherit the PIT's level-source assumptions. Saturation sets an
explicit overflow/fault indication and triggers bounded containment rather than
wrapping silently. Terminal state is permanently poll-readable/hung-up; failed
copyout cannot consume notification state. Wakeups are hints; predicates decide.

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

D1 will implement MCFG/DMAR/IVRS parsers, width-specific config transports and
topology inventory against these helpers and real firmware fixtures. D2 adds
resource acquisition/AML adapters. D3/D4 require separate Intel and AMD functional
evidence before D5 exposes grants. Every runtime adapter must carry its own
race/failure tests; passing the pure model cannot substitute for VFS/VM/IRQ
integration or physical retirement evidence.

Validation on the N100, 2026-10-20:

- `make -j2 test-device-contract check-gpr`: ASan/UBSan policy tests passed;
  73 production C++ objects, including the new helper, passed the GPR-only audit.
- Sequential `make -j2 test-service-execution SERVICE_TEST_CPUS=2` runs passed
  with `SERVICE_TEST_WAIT=auto`, `SERVICE_TEST_WAIT=waitpkg`, and AUTO with
  `USER_TEST_CPU=host,migratable=off,waitpkg=off` for masked fallback.
- Required WAITPKG qualified and recorded 1,888 worker hardware attempts,
  239 dispatcher attempts and zero PAUSE fallbacks. Masked AUTO reported no
  available/usable hardware waits, zero hardware attempts and PAUSE/park progress.

Logs are under `build/device-d0/`. These are functional regression results, not
performance measurements or coverage of a PCI/IOMMU implementation.
