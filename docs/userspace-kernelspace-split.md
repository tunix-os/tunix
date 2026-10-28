# Kernelspace and userspace architecture

Tunix will combine kernel-owned storage and memory management with isolated
userspace I/O services. The goal is a small set of explicit ownership boundaries,
efficient communication, and failures that can be contained without sacrificing
memory protection or scheduler fairness.

This document records the current architectural direction. It
separates that direction from existing implementation and experiments that still
need qualification. It does not define new syscall numbers or authorize starting
all of the subsystems below. Persistent filesystems, networking, and hardware
support remain separately scheduled implementation tasks.

## Existing foundations and planned ownership

The kernel currently provides scheduling, memory management, an immutable
embedded VFS root/devfs, credentials and descriptor rights, IPC transports,
scoped services, shared backing, and process-shared futexes. Libc provides SPSC
record rings and qualified bounded hardware waits followed by kernel parking.
The PIT bootstrap IRQ API and opt-in VT-d/EDU grants are implemented; general
physical PCI/MMIO/DMA assignment remains gated. The boot display and PS/2 input remain in-kernel.
An opt-in [kernel block/AHCI backend](storage.md) implements the initial storage
transport, alongside the reviewed userspace NIC service. A unified disk page cache,
persistent filesystems, general physical PCI/IOMMU assignment and GPU services
remain future work.

The table describes intended ownership as those facilities are implemented:

| Subsystem | Domain | Ownership and responsibility |
| --- | --- | --- |
| Scheduler and thread lifecycle | Kernel | CPU allocation, eligibility, affinity, preemption, waits, execution accounting, and retirement |
| Virtual and physical memory | Kernel | Page tables, frames, mappings, permissions, reclaim, and backing-object lifetime |
| VFS, page cache, filesystems | Kernel | File namespace and metadata, cached file data, file-backed faults, writeback, and descriptor infrastructure |
| Block drivers | Kernel | Storage queues, device-specific commands, DMA submission/completion, and storage error handling |
| Platform and device protection | Kernel | PCI discovery, assignment boundaries, IOMMU and interrupt remapping, restricted MMIO mappings, reset/revocation, and privileged platform operations |
| IPC authority and waiting | Kernel | Authenticated endpoints, rights, shared-memory objects, quotas, readiness, blocking, and peer-lifetime notifications |
| Initial service authority | Kernel | Build-authenticated service roles, compiled permission ceilings and controlled launch; role profiles and launch integration are upcoming |
| Service supervision and future delegation | Userspace within kernel authority | Startup/restart supervision; a later policy service may delegate within an explicit kernel ceiling |
| Network protocols | Userspace | TCP/IP, UDP, routing, connection state, and packet processing; application socket integration is deferred |
| NIC drivers | Userspace | Device-specific queue operations and packet-buffer submission within a kernel-enforced grant |
| GPU driver service | Userspace | Device-specific submission, GPU resource management, and command validation within a kernel-enforced grant |
| Compositor and shader compiler | Userspace | Display composition and shader translation, logically separate from device ownership |
| USB, audio, Bluetooth, HID services | Userspace | Device-specific protocols under an appropriate controller/interrupt/DMA grant |
| Applications | Userspace | Ordinary memory/VFS APIs and capability-controlled service connections; no implicit hardware access |

Logical boundaries do not require a process for every component from the first
implementation. For example, an initial network stack and NIC driver may share a
service process, with their interfaces kept explicit. Splitting them later must
preserve ownership and failure semantics. A GPU driver, compositor, and compiler
should have distinct responsibilities even if some initially share a process.

The kernel retains the mechanisms needed to enforce protection and lifecycle.
Userspace can make policy decisions, including restart and power-management
requests, without receiving unrestricted access to PCI configuration, CPU MSRs,
or platform-wide controls.

## Storage and memory management

VFS, the page cache, filesystems, and block drivers stay together in the kernel.
This provides kernel-local file-backed fault resolution and lets reclaim,
writeback, and filesystem metadata coordinate through ordinary kernel interfaces.
It avoids a mandatory userspace service round trip on the storage path.

A file-backed cache miss still requires validation, allocation, synchronization,
and possibly storage I/O. The faulting thread normally blocks while an
asynchronous device operation completes; it does not busy-wait in an exception
handler. No ordinary spinlock or retained VM pointer may span that wait. The
specific fault, truncate, dirty-page, writeback, and reclaim contracts must be
designed with the future page cache. This is not a zero-overhead `mmap` claim.

Kernel-owned storage can eventually load a root filesystem directly. The
existing embedded root remains a useful bootstrap and recovery source; this
architecture does not require removing it or prescribe a filesystem format.

This placement deliberately includes filesystem parsers and storage drivers in
the kernel's trusted computing base. Malformed metadata and driver bugs can
threaten the whole system. Bounds checking, permission enforcement, ownership
rules, and corruption handling remain necessary despite avoiding IPC crossings.

## Device authority and DMA lifetime

The [device-protection proposal](device-protection.md) expands this boundary into
PCI discovery, Intel/AMD IOMMU backends, grant and DMA lifetime rules, and staged
validation gates. Generic discovery/resource/acquisition/takeover mechanisms
and bounded VT-d/AMD-Vi EDU/NIC grants are implemented, with signed roles and
compiled kernel permission profiles. Broader delegation and physical
qualification remain gates. The
[D0 contract](device-contract.md) defines the broader lifecycle and integration
requirements; its pure helpers alone confer no hardware authority.

A device grant is an owning kernel object associated with an authorized driver
process and a hardware isolation boundary. Initially the kernel is the chief
grant authority: an Ed25519-signed executable identity selects a compiled role
profile, and a controlled launch path authorizes the running instance. SHA-512
binds the complete executable bytes to that role. Signature verification is
implemented; profiles and launch-time grants are separate upcoming steps. An
ordinary exec of a signed binary must not acquire OS service authority.
The [service identity plan](service-identity.md) defines this sequence. A later
userspace policy service can receive bounded delegation authority; no manager
hierarchy is needed for the initial first-party services. PIDs, pathnames and
service-name strings alone remain insufficient authorization.

Device assignment must distinguish three protections:

- CPU page tables restrict which MMIO regions the driver can access. Cache
  attributes follow the device/register specification; UC and WC are not
  interchangeable defaults.
- IOMMU mappings restrict device DMA to registered backing with explicit access
  rights. CPU virtual mappings alone do not constrain bus mastering.
- Interrupt routing and remapping constrain device-generated interrupts. The
  kernel retains control of privileged configuration and interrupt programming;
  a grant must not expose registers that bypass these controls.

Assignment is possible only at the isolation granularity actually supported by
the device and interconnect. Multiple PCI functions may share an isolation or
reset boundary. Such functions cannot be assigned to mutually untrusted owners
as though each were independently protected. The kernel must reject unsafe
assignment rather than infer isolation from a device name or CPU generation.
[Linux VFIO's isolation model](https://docs.kernel.org/driver-api/vfio.html#groups-devices-and-iommus)
provides useful background for these hardware constraints.

Before enabling device access, the kernel must establish DMA protection, allowed
MMIO mappings, interrupt ownership, accounting, and a supported teardown path.
The driver can then operate its queues directly. Descriptor rings commonly live
in DMA-visible RAM; MMIO doorbells notify hardware of submissions. Device-specific
ordering and completion rules remain the driver's responsibility within that
grant.

DMA registration must retain backing frames for the entire device-access period,
with defined behavior for unmap, fork/COW, resize, process exit, and cancellation.
Mappings require explicit direction/permissions, bounds, and resource charges.
Releasing a user mapping or an ordinary descriptor does not prove that a device
has stopped accessing its backing. Fork, exec, delegation, and grant revocation
need explicit rules before general device grants are exposed.

Containment must cover a compromised driver, not only cooperative shutdown. If
safe bus-mastering isolation is unavailable, the device cannot be exposed as a
sandboxed userspace driver under this design.

## IPC and shared-buffer ownership

Reuse the mechanisms in [ipc.md](ipc.md): authenticated control connections,
capability transfer, shared backing, readiness, and existing bounded rings.
The kernel enforces authority, lifetime, quotas, and sleeping/waking. Userspace
libraries and services implement versioned protocols and operate shared queues.
The kernel does not need to inspect every data record or allocate a bespoke ring
for every protocol.

Small control messages should normally be copied. Bulk traffic can use reusable,
registered buffer pools whose ownership transitions are explicit. A pool protocol
must specify buffer IDs and generations, offsets and lengths, permitted readers
and writers, publication, completion, cancellation, and the point at which reuse
is safe. Connection, request, queued-byte, pinned-memory, and outstanding-DMA
limits must remain bounded and charged through retirement.

Begin with one producer and one consumer per direction. Multiple clients or
workers can use separate queues. Add MPSC/MPMC only when a workload demonstrates
the need and its reservation/publication protocol handles abandoned operations.
Queue capacity, batch size, and per-client service limits must prevent a busy
client from monopolizing a shared service.

Acquire/release publication establishes ordering for cooperating participants;
it does not make a hostile peer's writable memory immutable. Validate shared
indices and lengths against private bounds, and copy security-sensitive metadata
before interpreting it. That private snapshot still needs validation. Payloads
that must remain stable require an enforceable ownership or immutability
mechanism, not merely a read-only receiver mapping.

The current SPSC record API copies records into and out of shared storage. A
future bulk-buffer API can avoid those copies where safe and useful. Neither
shared memory nor DMA alone establishes end-to-end zero-copy operation. Measure
registration, synchronization, cache traffic, validation, and reclamation as part
of its cost.

## Hardware waits and kernel parking

Correctness and progress must hold with MWAITX and WAITPKG unavailable or masked.
Keep the current qualification and fallback policy in
[synchronization.md](synchronization.md): CPUID enumeration is insufficient;
execution and clock qualification are required. AUTO retains its measured
backend/operation distinctions. The N100's WAITPKG results do not establish the
best MWAITX policy on a different system.

The wait protocol is:

1. Publish data and advance the associated event with the required atomic ordering.
   Notify the kernel when the peer may be parked.
2. A waiter checks its predicate. If useful and supported, it makes bounded
   monitor/recheck/wait attempts using the existing wait helpers; otherwise it
   uses the bounded fallback or parks promptly.
3. Before parking, enroll as a potential sleeper and recheck the event. The
   kernel wait checks the expected event value atomically with wait enrollment.
4. Publication, completion, closure, timeout, signals, and peer death resolve
   through the defined event/lifetime protocol. Recheck the predicate on wake.

An atomic check of an unserviced counter alone is insufficient: publication can
race the transition from checking to sleeping. Preserve the existing ring's
paired enrollment/recheck and conditional-wake protocol when extending it.

UMWAIT/MWAITX do not park a schedulable thread, run another thread on its CPU, or
wake a peer that is already asleep in the kernel. A timeout does not establish
that the peer is descheduled: it may be processing other work, blocked on I/O,
or preempted. Hardware waits may return without the desired predicate becoming
true, so every path remains bounded and rechecks state.

Keep backend-specific timing and state hints inside the helpers. UMWAIT uses an
absolute TSC deadline; timed MWAITX has a different operand contract. C0.1 is an
Intel WAITPKG state description, not a universal MWAITX mode. Use the qualified
clock conversion instead of assuming CPU frequency equals TSC frequency or that
an arbitrary counter instruction is interchangeable with RDTSC.

There is no fixed 40–100-cycle wake or request-completion guarantee. Speculation
windows are tuning parameters, and wake latency is distinct from service time.
[Intel's instruction documentation](https://cdrdv2-public.intel.com/671294/252046-sdm-change-document.pdf)
describes implementation-dependent waiting behavior and OS timeout controls.

A useful performance target is no IPC-induced syscall or context switch for an
uncontended transfer between concurrently running peers. This does not promise
that interrupts, preemption, or other activity disappear. The N100 has no SMT;
benefits from releasing resources to an SMT sibling require a different host.

## Scheduling and optional service handoff

Applications and services remain in the ordinary preemptive CPU-local EEVDF
scheduler. Affinity and per-queue worker placement remain available. Having more
services than CPUs requires multiplexing, but does not justify prohibiting
pinning or assuming every service owns a dedicated core.

The baseline uses existing waits, wakeups, and scheduling. A later experiment may
add an endpoint-associated wait with an optional service-handoff hint. This is a
proposal, not an implemented syscall or a prerequisite for userspace drivers.

The endpoint would identify an authorized service relationship and retain its
lifetime. A generation-safe request/completion identity would identify the work
being awaited. The design must define how a worker associates with that endpoint
and how dispatch changes when several workers can service it. An arbitrary PID
neither identifies the responsible worker nor establishes authority to affect it.

A handoff hint may favor an eligible worker while respecting affinity, execution
state, CPU ownership, service debt, virtual deadlines, unfinished requests, and
bounded dispatch protection. It cannot force an ineligible thread to run, make a
thread execute on two CPUs, or bypass an unrelated wait dependency. Ignoring the
hint must preserve correctness and eventual progress under ordinary scheduling.

Do not always migrate the worker onto the caller's CPU. Placement must consider
the worker's queue ownership, interrupt affinity, and working set as well as the
caller's freshly written data. A local handoff is a possible optimization, not a
cache-warmth guarantee. Completion wakes the caller through the normal event
protocol; reciprocal PID-based yielding is unnecessary for correctness.

The accounting requirements in [scheduler-plan.md](scheduler-plan.md) and the
current [scheduler comparison](scheduler-comparison.md) remain authoritative.
Yield, block/wake, migration, and handoff must not manufacture a fresh request or
erase debt. EEVDF virtual deadlines do not guarantee wall-clock IPC deadlines.
There is no new epoch-replenishment or priority-tier front-insertion policy here.

Actual budget donation, priority inheritance, and transitive donation are later,
separate proposals. Before implementation they need a model covering concurrent
clients, batched work, partial completion, cancellation, caller exit, cross-CPU
charging, dependency cycles, and interaction with ordinary service entitlement.
A hop limit bounds traversal but does not prevent cycles or prove fairness.
Evaluate a simpler handoff first; adopt donation only if its benefit justifies the
additional accounting and lifetime machinery.

## Socket integration deferred

The userspace network-stack direction is agreed; the application socket boundary
is intentionally open until networking work begins. This document does not choose
a kernel socket proxy, a libc-only adapter, or a final socket descriptor ownership
model.

That work will decide how native asynchronous operations and POSIX-facing APIs
interact with read/write, readiness, descriptor duplication and transfer,
fork/exec/close, blocking, signals, and service restart. Existing implemented
local IPC and descriptor contracts continue to apply in the meantime. No change
to those contracts is implied by this architecture document.

## Failure containment and recovery

Containment is mandatory; successful restart depends on the device and failure.
Kernel enforcement must remain effective when the service cannot cooperate.
A service supervisor can decide whether and when to restart after the kernel
reports the resource state.

For a device-owning process, teardown must stop new admissions, revoke CPU access
to submission/control mappings, control interrupt delivery, and quiesce or
isolate DMA before reclaiming backing. Acknowledged CPU TLB shootdowns and the
required IOMMU/device translation invalidations are part of revocation. The
precise reset, DMA-drain, and invalidation ordering is hardware-specific; an
issued reset or invalidation request is not proof that outstanding accesses have
finished.

FLR and independent engine resets are not universally supported. Reset can fail
or affect other functions within a shared reset boundary. The framework must
report these limits and prevent conflicting ownership. If safe completion cannot
be established, quarantine the device and retain affected backing rather than
reassigning it or freeing pages still exposed to DMA. See the
[PCI reset interface](https://www.kernel.org/doc/html/next/driver-api/pci/pci.html)
for examples of supported, unsupported, and failed reset outcomes.

| Failure | Required containment and client behavior | Conditional recovery |
| --- | --- | --- |
| Application exit | Retire its operations and references; retain shared or DMA backing while other owners or devices still need it | Other clients continue subject to service protocol and quotas |
| Network stack or software service exit | Fail old connections and wake affected clients; do not retarget old handles to a replacement instance | Supervisor starts a new generation; clients explicitly reconnect |
| NIC or peripheral driver exit | Revoke device authority, contain DMA/interrupts, and fail affected operations | Reset and regrant only after isolation and safe resource retirement are established |
| GPU driver exit | Contain device access; report lost contexts and possible display loss | Reinitialize supported hardware; uninterrupted display recovery is not guaranteed |
| Kernel storage/filesystem fault | Handle ordinary I/O errors explicitly; a kernel integrity failure can require a fatal stop | Crash dump only if a separately reliable path exists; the failed storage stack cannot guarantee it |

A request timeout or disconnected service does not prove an operation never
executed. Protocols must define acceptance and completion, cancellation races,
and whether retry is safe. Use connection generations and request IDs; do not
silently replay non-idempotent operations after restart. A dead process cannot
reliably publish a shared-ring closure, so control-connection lifetime and kernel
notifications remain necessary. Unmapping one process does not revoke another
process's retained mapping.

## Implementation sequence and acceptance gates

The first software milestone is specified in [the service execution contract](service-execution.md),
including protocol contracts, coverage and acceptance tests.

This sequence describes dependencies for future work, not a request to implement
all stages now. Kernel storage work can proceed independently when requested;
networking is not a prerequisite for adding a filesystem.

1. **Software contracts implemented.** Preserve service/worker association,
   request acceptance/completion, buffer transitions, quotas, shutdown, and
   restart generations. Preserve the existing IPC and scheduler contracts.
2. **Software runtime and baseline implemented.** Copied/shared services use
   ordinary EEVDF. Maintain coverage for malformed peers, full queues,
   enrollment/publication races, cancellation, client/service death, and cleanup.
   Keep copied/shared baselines and their open measurement work separate from handoff.
3. **Device protection in progress.** General discovery/control mechanisms and
   the bounded VT-d laboratory are implemented. Complete reviewed group authority,
   physical handoff and remaining vendor qualification before general assignment. Admit bus mastering only after
   protection and failure paths are validated.
4. **Bring up one userspace NIC service.** Choose a supported device with a
   documented programming/reset model. Validate packet flow, bounded resource
   use, driver death, and supported restart or quarantine. Decide the deferred
   socket boundary as part of network-stack design.
5. **Measure optional handoff.** Use an endpoint-aware experiment only after the
   baseline is functional. Model accounting and lifetime races, then compare
   latency, CPU consumption, throughput, fairness, and migration against ordinary
   wakes. Keep the optimization optional unless evidence supports adoption.
6. **Expand device services and revisit donation.** Apply proven ownership rules
   to peripherals and graphics. Design GPU-specific memory, command validation,
   reset, and display ownership separately. Transitive donation remains deferred
   until the simpler mechanisms demonstrate a need.

Validation must cover hardware waits enabled and disabled, single-CPU progress,
multiple clients, cross-CPU operation, resource exhaustion, and retirement after
faults. Fairness tests must include a busy service, competing clients, and an
unrelated runnable workload so that lower IPC latency cannot hide starvation.
DMA lifetime tests must cover unmap/exit with outstanding work and failed reset;
no test may treat an unavailable isolation mechanism as successful coverage.

For performance work on the N100, use two guest vCPUs, sequential runs, and no
concurrent build or host stress workload. Record verified affinity, backend and
clock qualification, message/batch sizes, placement, and latency distributions.
Measure copies, registration, wakeups, context switches, migrations, CPU time,
and sustained load where relevant. Keep functional emulator results distinct
from physical-device isolation tests and hardware performance claims. Do not run
the opt-in sixteen-thread queued-spinlock stress test as a background check.
