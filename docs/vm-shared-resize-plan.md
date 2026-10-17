# Shared-memory resize and invalidation plan

Status: proposed, not implemented. Recorded 2026-10-15 after the IPC continuation
review. The current mapped-object/futex-pin EBUSY restriction remains in force.
See [IPC scope](ipc.md) and the independent [scheduler proposal](scheduler-plan.md).

## Problem and scope

Support resizing named shared memory while mappings exist, including shrink,
regrowth, fault behavior beyond EOF and retained shared-futex waiters. This is
an object-backed VM extension, not a persistent filesystem or scheduler change.
A better scheduler can improve latency and contention but cannot make stale PTEs
or unowned aliases safe. This work can proceed independently of scheduler policy.

The current implementation has three relevant guarantees:

- `SharedObject` owns its frame array and references to populated frames.
  Mapping backings count leases; resident PTEs hold independent frame references.
- Space topology leases and page-domain locks protect faults, checked copies,
  COW, splitting and unmapping. `populate_locked` assumes the shared extent stays
  fixed while any mapping exists.
- Shared futex keys retain an object and a direct word alias. Object retention
  currently suffices because resize rejects live mappings and futex pins.

`resize_shared` swaps arrays under `seal_lock`; faults use object page-domain
locks. The exclusion between these paths is the current no-mappings rule, not
mutual exclusion between those locks. A local removal of EBUSY is unsafe.
`resolve_fault` also returns only bool, so the signal path cannot distinguish
absent backing from ordinary mapping/protection failures.

## Proposed ownership and locking

Introduce a bounded reverse mapping index recording object, space, virtual range
and object offset. Register it before a mapping becomes externally reachable;
prepare split/fork metadata before publication; remove entries during unmap and
space teardown. A shared Backing is not sufficient: forked spaces and split
regions can reference it independently.

Space pins obtained through this index need a retirement protocol. Do not give
each mapping a permanent owning Space reference: Space already owns the regions
that retain the object, which would create a cycle. Specify index unlinking and
try-retain under a lifetime lock, or a dedicated retirement state, before coding.
No zero-reference Space may be resurrected. Snapshot storage must be bounded and
allocation failure must precede irreversible mutation.

Use a sleeping per-object resize transaction and an extent generation/state.
Retain the existing topology -> page-domain ordering on ordinary accesses. The
resizer must release index/metadata spinlocks before taking topology locks or
issuing shootdowns. A fault/map/fork that encounters an extent change must drop
any locks needed by the resizer before waiting, then restart and revalidate.
Generation checks alone are insufficient unless they also prevent publication
of a PTE after that space has been scanned.

Before implementation, write the complete lock/state transition table for:
fault/copy, map/protect/split, fork, unmap/exit, resize, seal and futex admission.
Decide which paths restart and which share an extent lease. Avoid a global VM
lock and avoid holding several space topology locks simultaneously if a staged
invalidation protocol can establish the same guarantee.

A temporary all-spaces scan is possible, but still requires safe space lifetime,
extent serialization and publication exclusion. Prefer an object index so work
scales with the affected mappings. Start without CPU hotplug assumptions.

## Resize transaction

1. Validate descriptor authority, object mutability, seals, length and quota.
   Preallocate the replacement array and necessary transaction metadata. Specify
   a single linearization point and which failures are possible before it.
2. Publish the in-progress extent state, exclude new incompatible page accesses,
   and obtain safe mapping snapshots. Coordinate fork/map publication so no new
   alias escapes the transaction.
3. For each affected space, remove PTEs for discarded pages while preserving VA
   reservations. Include retained PROT_NONE leaves and both KPTI roots' shared
   lower-table mappings. Exclude checked-copy aliases using existing leases.
4. Complete targeted TLB shootdowns before dropping PTE/frame ownership. The
   object frame reference alone does not revoke a user's existing translation.
5. Clear the partial-page suffix under a protocol that accounts for writable
   user aliases. A kernel metadata lock alone cannot stop ring-3 stores. Decide
   whether temporary write protection and a second shootdown are needed; do not
   claim deterministic zeroing while concurrent writers can repopulate it.
6. Publish the final extent/array and generation, release retired frames and
   quota, and wake restartable faults/admissions. Growth makes zero-filled backing
   available on demand. Bounds checks must use the current extent, including
   overflow and page rounding.

Mapping beyond current EOF, regrowth of existing reservations, and a shrink to
zero need explicit tests. Define whether fixed native sealed objects retain their
existing stricter map admission separately from resizable named objects.

## Futex and fault contracts

Pin the physical frame independently for every shared futex alias before it can
survive removal from the object array. Release the pin only after all predicates,
timer callbacks and queue membership are quiescent. Keep predicates nonfaulting.

Decide the behavior of already admitted waiters when their word is truncated:
either explicitly interrupt/invalidate them, or preserve their admitted wait on
the retired frame with a documented wake protocol. Object+offset reuse after
regrowth must not accidentally make old predicates inspect a new frame. A backing
generation in keys may help, but the public wake semantics must be designed with
it. Do not silently strand an indefinite waiter. This is an unresolved contract
to settle before implementation, not an assumed POSIX futex requirement.

Replace the fault bool with a result distinguishing resolved, protection/unmapped,
backing-EOF and allocation failure. Add SIGBUS/si_code handling for backing EOF;
checked syscall copies return EFAULT rather than delivering a user fault signal.
Specify OOM behavior without misreporting it as a backing-EOF fault.

## Implementation slices and acceptance

| Slice | Deliverable | Required evidence |
| --- | --- | --- |
| V1 | Mapping index and retirement protocol, resize still restricted | Fork/split/unmap/exit races, metadata OOM rollback, no reference cycles |
| V2 | Typed faults and extent admission | EOF versus protection signals, checked-copy faults, boundary/overflow cases |
| V3 | Extent transaction and live invalidation | Aliases across processes, active remote CPUs, PROT_NONE, shrink/regrow/zero and partial pages |
| V4 | Independent futex frame pins and truncate interaction | WAIT32/WAIT64, timer/signal/wake/unmap/regrow races, indefinite-wait progress |
| V5 | Qualification and contract updates | 1/4/16 CPUs, host tests, GPR audit, production ring-3 boot and full IPC/VM regressions |

If V3 initially keeps EBUSY for futex pins, label that intermediate limit and do
not call live resize complete until V4 passes. Measure fault/copy overhead with
resize inactive, resize cost versus affected spaces/pages, and shootdown counts.
Keep allocations out of IRQ/runqueue locks and retain scheduler-safe checkpoints.

## Deferred adjacent work

General memory revocation, writable persistent files, page-cache writeback, NUMA
page migration and VM overcommit policy are separate projects. This plan should
not introduce them as prerequisites for shared-object resize.
