# Dynamic task and process scalability

Status: Stages 1–6 implemented; qualification and remaining limits recorded below,
2026-10-17. Stages 1–3 were committed as `9f756bc` before this continuation.
Baseline: `5a5387d`. The goal is resource-limited task admission rather
than small compile-time task tables, with bounded scheduling/IRQ work and safe
reclamation. Supporting a large ID space is not evidence that millions of live
tasks fit in RAM or that millions of runnable tasks perform well.

Use CPU-local EEVDF/H1 as the production path. Keep the 32-logical-CPU hardware
limit separate from software task capacity. This work does not require CPU
hotplug, larger CPU masks, a filesystem, full cgroups, NUMA placement or a new
IPC architecture. Preserve existing pthread, fork/exec, signal and IPC behavior.

## Baseline audit (before Stage 1)

| Component | Baseline constraint | Required change |
| --- | --- | --- |
| `kernel/proc/thread.cpp` | Static storage and linear allocation of 128 Thread slots | Dynamically allocated stable objects; explicit admission and destruction |
| `kernel/proc/process.cpp` | Static storage and linear allocation of 32 kernel process owners | Dynamic owners and constant-time membership unlink |
| `kernel/proc/userspace.cpp`, `user_internal.hpp` | User Process and Task objects already use the heap, but a 32-entry registry bounds admission; PID lookup and maintenance scan it | Indexed PID/TID registry, family/group indexes and retirement queues |
| User IDs | One increasing signed 32-bit PID/TID counter; exhaustion can panic during task preparation | Reserved/recyclable identities, failure rollback and internal generations |
| H1 accounting | Intrusive trees already exist, but `maximum_members=4096`; pruning and coordinate rebasing can walk many members under the queue lock | Audited arithmetic bounds, scalable debt/epoch handling and bounded maintenance |
| H2 accounting | 128-member arrays/bitmap, whole-domain charging/sorting, affinity flow workspace | Explicit experimental-policy boundary; a scalable replacement needs a separate model |
| `kernel/include/kernel/timer.hpp` | 128 timers per CPU | Allocation-free intrusive ordered timer index |
| `userspace/libc/thread.cpp` | 256 pthread registry slots; linear publication/reaper/fork scans | Dynamic paged identities and event-driven detached cleanup |
| SysV semaphore undo | `Undo undo[user::max_processes]` per set | Sparse, charged process/set undo records |
| Managed kernel VA | 1 GiB, bitmap-based arenas | Sparse reservations over a larger audited kernel allocation range |
| Per-thread backing | 64-KiB kernel stack, 32-KiB kernel shadow stack, xstate and user state | Account actual costs; preserve protection while measuring footprint |

Kernel stacks alone cost 96 KiB per thread: approximately 9.16 GiB for 100,000
threads or 91.55 GiB for one million. User Task embeds four 4-KiB signal-state
images, before the rest of its metadata, userspace shadow stack, TLS and ordinary
stack. These figures exclude page tables, guards and allocator overhead. Dynamic
objects alone cannot make million-task guests practical on the current machine.

## Object lifetime and allocation

Allocate Thread and kernel process-owner objects through the existing sharded
heap first. Their addresses remain stable until final destruction. Introduce
typed construction/destruction helpers and explicit allocation errors; add
specialized slabs or per-CPU magazines only if lifecycle measurements justify
them. Any caches must be bounded, charged and drainable. The boot kernel owner
and genuinely per-CPU structures can remain permanent.

Creation is a transaction:

1. Reserve task/process counts, required kernel bytes and an identity.
2. Prepare objects, index nodes, guarded stacks, xstate, shadow backing and
   memberships outside spinlocks and scheduler locks.
3. Publish a fully initialized object and its owning references. A reserved ID
   is not a visible process/thread. Start execution only after publication.
4. On failure, undo publication where applicable and release every reservation
   and prepared allocation. ID/quota exhaustion must return an error, not panic.

Keep distinct references for creation, execution, registry membership, scheduling,
wait/timer ownership and queued cleanup. Lookup returns an owning lease acquired
while the index lock still protects publication. Never retain an unprotected raw
pointer after dropping its lookup lock. Use checked reference increments and
release/acquire finalization; no resurrection or silent reference overflow.

Separate logical exit, off-stack retirement, execution-resource reclamation and
final object destruction. A short-lived lookup pin may retain terminal metadata
without indefinitely retaining stacks. Audit every Thread/Task API before allowing
this split: a lease to retired metadata must not authorize access to freed
execution state. Keep a smaller tombstone/status record where necessary. Audit
every reap/destroy caller: success consumes its owning reference and may now
invalidate the pointer immediately, unlike the old permanently allocated slots.

Preserve the clear-child-TID contract: release-store zero and wake its futex only
after the old root/stack is inactive and required kernel/user shadow resources
are reclaimed. Do not access the departing user's completion storage afterward.
Process wait status remains unavailable until siblings, VM and IPC/IRQ authority
are quiescent. A failed wait-status copy leaves the claim recoverable.

## IDs, lookup and membership

Retain signed positive 32-bit userspace PID/TID values and opaque 64-bit
`pthread_t`; do not expose kernel pointers or force a new pid_t ABI. PID and TID
allocation share a namespace. The leader's PID reservation survives leader-thread
exit while its process still exists. Process-group IDs remain reserved while a
group uses them, even if its original leader has exited.

Use a sparse radix/page directory with bounded fanout and sharded leaf locks.
Leaf occupancy bitmaps plus free-space summaries avoid scanning all live IDs to
allocate one. Allocate missing directory/leaf pages outside locks, then recheck
before installing. Publication pins the leaf and object; removal makes lookup
fail before returning the slot to allocation. Initially retain empty directory
pages until a separate safe trim pass; account their high-water cost and reclaim
them under protected parent/leaf ownership, not by freeing beneath readers.

An internal identity includes a generation/incarnation in addition to the numeric
ID. Reused numeric PIDs have normal PID semantics; old internal handles must not
resolve to the new object. Exhausted generations retire their slot. Parent links,
pending work and durable kernel authority use owning object references or checked
incarnations, not a saved PID alone. Audit IRQ ownership, IPC undo and group IDs
when enabling reuse; signal information and peer-credential snapshots may retain
historical numeric IDs without becoming authority handles.

Keep Thread, kernel owner and userspace Process as separate types initially;
merging them is not required for scalability. Index userspace TIDs as well as PIDs
so directed signals do not scan all threads. A TID lookup pins its Task/Thread
lifetime, then checks process membership and credentials under the appropriate
locks. Kernel thread identities remain a separate internal identity space.

Use intrusive doubly linked/indexed memberships for process threads, parent
children and process-group members. Add a parent-owned waitable-child queue so
ordinary waitpid does not scan the global registry. Specific-PID waits use lookup;
group waits use group/child membership. Reparenting, group changes and status
claims use stable lock ordering and retain references before dropping locks.
Do not hold a registry lock while acquiring arbitrary process locks or copying
user memory.

Global delivery such as kill(-1) necessarily visits many processes. Implement
bounded, pinned batches with a stable iteration cursor and an explicit concurrent
creation/removal contract; never allocate a total-process-count stack snapshot.
Use creation incarnations/watermarks to prevent PID reuse from duplicating or
indefinitely extending an iteration. Group delivery traverses its own members.

## Event-driven reclamation

Replace the global pending-bit/full-registry scan with intrusive retirement/work
queues. Off-stack publication transfers an existing lifetime reference or adds a
queue reference before publishing the node. The producer must not touch the node
after making it reclaimable. Queueing performs no allocation and wakes an ordinary
cleanup worker; no periodic polling tick is introduced.

Use CPU-local queues with ordinary workers distributed by LLC, bounded batch
drains and backlog counters. Serialize finalization of a particular process with
an explicit ownership token/state, not one global BSP consumer. The last task
triggers process finalization exactly once. Retain event coalescing and recheck
before parking, including events arriving during a drain.

Existing BSP-only IRQ-controller teardown remains a small, explicit finalization
phase serviced on the BSP. Other workers must not publish zombie status before
that phase completes. VM frees, shootdowns and file/IPC release happen with no
retirement/index/runqueue lock held. Callback/interrupt paths only publish work;
they never free an active stack or perform blocking reclamation.

## Resource admission and observability

Introduce account objects for global resources, real-UID usage and process
resources. Track reserved, live and retiring task/process counts; zombie records;
kernel stack/shadow/xstate bytes; object/index bytes; and retained allocator caches.
Keep resident backing distinct from reserved VA. User mappings remain governed
by VM accounting; do not charge a shared address space once per thread or claim
RSS accuracy without tracking actual page ownership.

Reservation tickets atomically enforce all applicable limits with rollback.
Acquire multiple account locks in a documented stable order, release them before
allocation, and never account on every context switch. Hard limits must not
overshoot under concurrent fork/clone. A later per-CPU credit cache may reduce
creation contention only while preserving the same hard limit.

Retain charges through retirement until the associated resource is actually
released; otherwise churn can accumulate an uncharged cleanup backlog. Reserve
a small kernel-worker/emergency budget unavailable to ordinary user creation so
exhaustion cannot prevent cleanup. Privilege may adjust authorized limits but
does not bypass the global safety budget. Revalidate admission around credential
changes and define how existing charges retain or transfer their owner.

Use boot-configurable global safety budgets and per-user/per-process soft/hard
limits. Provide getrlimit/setrlimit-style interfaces for the implemented subset;
document Linux-compatible RLIMIT_NPROC task counting as an extension rather than
claiming full POSIX resource-limit support. Map fork/clone admission failures to
EAGAIN and genuine allocation failures to ENOMEM where the syscall contract
requires it; pthread_create keeps its documented error contract. Expose diagnostic
usage/high-water/denial-reason and cleanup-backlog counters without kernel addresses.

Sparse SysV undo records carry their own charges and lifetime references, are
prepared before set locks, and preserve operation atomicity and exit adjustment.
Unrelated intentional IPC object/message limits need not disappear in this work.

## Scheduler, timers and memory

H1 ready/delayed trees are already intrusive; no allocation belongs in enqueue,
dispatch, wake, or the interrupt path. Remove the 4,096 member check only after
proving aggregate-weight, weighted-sum, division and coordinate bounds for the
configured task budget. A wide ID/resource bound is acceptable; a hidden small
per-queue table limit is not. Preserve debt, request and migration semantics.

Address rare O(n) paths as well as ordinary selection: queue-relative epochs/lazy
tree translation should replace eager coordinate rebasing. Delayed-debt pruning
needs aggregate-index operations or a budgeted maintenance design with explicitly
verified accounting semantics. Merely truncating the prune loop changes virtual
time and is not a valid optimization. Prove threshold stabilization and bound
work per IRQ observation against the rational model before adopting the change.
No claim of worst-case logarithmic scheduling follows from the AVL tree alone.

Replace the fixed timer heap with an intrusive balanced tree, keyed by deadline
and a stable tie-breaker, with a cached earliest node. Timer objects supply their
own links. Preserve CPU affinity, cancellation/deferred ownership and the 32-event
hard-IRQ drain budget. Additional expired events request another one-shot event;
they do not cause an unbounded handler or a periodic scheduler tick.

Expand managed kernel VA using sparse extent reservations and lazily populated
metadata/page tables. Audit the full virtual layout first; do not enlarge a giant
bitmap for every possible page. Preserve independent arenas, failure rollback,
guards, CET alias protection, KPTI exclusions and acknowledged TLB retirement.
This is separate from shared-memory truncation in `vm-shared-resize-plan.md`.

Initially retain current stack sizes and full eager xstate preservation. Measure
stack high-water/call-depth and move cold signal-save storage or diagnostic
scratch off hot objects before considering smaller stacks. Kernel shadow-stack
growth or demand paging is a separate protection design; do not weaken CET to
increase the task count. Modern scalar bit operations, cache-line separation and
existing capability-gated monitor idle remain useful; lock-free publication,
128-bit atomics or additional wait instructions are not prerequisites.

H2 is a separate architectural choice. Its global rate recomputation and
per-observation charging are unsuitable for million-task domains regardless of
array allocation. Recommended scope: make H1/FIFO dynamically scalable and retain
the current H2 as an explicitly bounded small-population reference experiment,
with admission rejected cleanly before publication when its limits apply.
Never silently cap the production H1 path or silently substitute a different
policy for H2. A scalable shared-LLC successor needs incremental/lazy entitlement
accounting and bounded affinity selection, checked against the exact small model.
Affinity-class aggregation or a bounded selection frontier are hypotheses, not
yet-proven equivalent replacements. Removing H2's bound is not included in a
claim that the initial dynamic H1 implementation is complete.

## Libc threading

Replace the 256-slot registry with lazily allocated registry pages and scalable
free-slot/index lookup. Define a new internal slot/generation encoding inside
the existing opaque pthread_t width; preserve stale-handle rejection and fork
repair. The raw-clone TLS prefix remains the only safe prefix to inspect until a
registry match proves ownership. Preserve the 32-bit prefix hint or version its
internal interpretation explicitly; do not read beyond it speculatively.

Keep current()/pthread_self inexpensive through a stable paged lookup or validated
TCB fast path. Thread exit/detach queues reclamation candidates; joinable exited
threads retain results until join. Detached cleanup waits for kernel completion
and never rescans every live thread on each event. Fork takes a consistent runtime
snapshot and repairs the child's vanished-thread state, including once frames,
TLS, registry generations and reaper ownership. Some fork work is inherently
proportional to inherited state; keep it outside short registry lock scopes where
the transaction protocol permits. Do not relax ordered atfork/atexit semantics.

## Implementation sequence and gates

Implement in reviewable stages; update this document with evidence and any
revised contracts. This proposal does not authorize publishing a claim of
million-task qualification after merely removing constants.

| Stage | Work | Exit evidence |
| --- | --- | --- |
| 1. Admission and lifetime primitives | Error propagation, reservation tickets, dynamic Thread/kernel-owner allocation, staged rollback and destruction | Allocation failure at every preparation step; held lookup/join references; old 128/32 caps crossed by controlled tests without leaks; H2 admission remains checked |
| 2. IDs and relationships | Sparse PID/TID registry, ID recycling/generations, child/group/TID indexes, dynamic SysV undo | Lookup-vs-exit/reuse races, leader-exit/PGID lifetime, directed signal authorization, EFAULT wait claims, reparent/fork/group concurrency; no common-operation global scans |
| 3. Retirement and timers | Distributed queued reclamation, last-task finalization, BSP controller phase, intrusive timers | More than 128 timed waiters on one CPU, concurrent exit/cancel/wake, reference-held retirement, idle parking, bounded IRQ work and cleanup backlog drain |
| 4. H1 and kernel VA scaling | Arithmetic audit, lazy epochs/debt cleanup, sparse larger VA reservations and footprint telemetry | More than 4,096 accounted tasks on one queue in model tests; forced coordinate-boundary/debt storms; VM rollback/CET/KPTI/shootdown coverage; no allocation under queue/IRQ locks |
| 5. Runtime and resource interfaces | Dynamic pthread identities/reaper, fork repair, resource-limit ABI and credential accounting | More than 256 pthreads in one process, concurrent quota exhaustion/recovery, inherited soft/hard limits, kernel reserve progress, TLS/once/atfork/signal regressions |
| 6. Scale qualification and policy report | Host-scale models plus real guest lifecycle/scheduling/IPC workloads; H2 successor feasibility recorded separately | Functional/resource gates and reproducible capacity/performance curves below; exact measured limits, remaining memory costs and H2 restriction documented |

Admission tickets precede removing limits, so intermediate kernels remain safe.
Stage 1 uses conservative configurable budgets until the registry, timer, VM and
H1 gates are removed; raise test budgets only as dependencies permit. Unit tests
can cross former owner/thread caps before full userspace integration crosses all
limits. H2 retains the explicit restriction above throughout this sequence.

## Qualification and performance plan

Separate tests of many existing sleeping tasks, many runnable tasks, fast
creation/destruction and many separate address spaces. Target the Tunix guest itself: progress through 256, 1,024, 4,096, 16,384 and
65,536 live tasks as dependencies and memory permit; exceed 32 processes and
256 pthreads. The user authorizes up to 32 GiB of VM RAM for this qualification.
A small-memory VM is not expected to sustain the largest population. Keep the
96-KiB kernel stack footprint initially; reducing it is not a prerequisite.
Use larger host-model populations (including million-node index tests) to check
algorithmic growth without presenting them as million-thread guest coverage.
At each guest population record measured RAM/VA budgets and verify sufficient
host memory to avoid host swapping contaminating results. The user explicitly
prioritizes H1; optimizing or redesigning H2 is outside this implementation.

Measure create/join and fork/wait throughput/p50/p99, live bytes per task/process,
index/cache retained bytes, lookup latency during churn, cleanup backlog/drain
latency, timer storm IRQ duration, runqueue lock hold time, fairness/wakeup tails,
and idle timer/IPI counts. Repeated churn must return live charges and reclaimable
backing to baseline; bounded retained caches must be reported separately.

Retain the pinned 5950X same/split-LLC and SMT methodology with dedicated helper
cores, alternating variants and immutable images. Do not conflate guest scheduled
wall time with host CPU residency. The 32-vCPU profile remains functional coverage
when no separate helper cores can be reserved. Keep 1/4/16/32-CPU full regressions,
production ring 3, forced clock/idle/xstate backends, GPR audits, ASan/UBSan host
tests and CPU-feature gates. Exercise tiny configured quotas as well as high ones.

Critical design gates are safe ID reuse, exact resource rollback, no premature
clear-child-TID/status publication, and bounded scheduler/IRQ maintenance. Any
failure of those gates blocks increasing production admission. Performance
regressions require diagnosis and reporting, not hiding them behind average
throughput or claiming that an ID-space ceiling is a supported workload size.


## Stage 1 implementation record

Thread and kernel process-owner objects now use the kernel heap. The permanent
bootstrap owner remains in static raw storage; it is explicitly constructed
before publishing threads and requires no global destructor. Process membership
has previous/next links for constant-time detach. A successful reap/destroy frees
metadata immediately. Existing references, off-stack retirement, timer cleanup,
CET shadow unsealing and clear-child-TID ordering remain required.

A move-only admission ticket reserves an internal non-recycling identity, an
object count and required bytes before allocation. Tickets progress through
reserved/live/retiring states and release their charge only after storage is
freed. Internal ID exhaustion returns failure rather than wrapping or panicking.
User PID/TID indexing and recycling remain Stage 2 work; the current user TID
exhaustion path now returns EAGAIN rather than panicking. Backing allocation
failure propagates ENOMEM through clone/fork, distinct from EAGAIN admission
failure. Unpublished cancellation refuses additional retained references.

Historical Stage-1 build settings (superseded by the Stage-6 defaults below):

| Setting | Stage-1 default | Stage-1 allowed range |
| --- | --- | --- |
| `TASK_THREAD_LIMIT` | 256 for H1/FIFO; 128 for H2 | 128–4,096; H2 at most 128 |
| `TASK_PROCESS_LIMIT` | 128 kernel owners | 64–4,096 |
| `TASK_MEMORY_MIB` | 64 | 16–1,024 |

These are admission budgets, not array sizes or a promise that every combination
fits current VA/timer/runtime constraints. Counts include construction and
retirement backlog. User-origin objects cannot consume the kernel's reserved
share of 32 threads, eight owners and 4 MiB; kernel objects still obey total
budgets. The bootstrap owner is permanent and uncharged. Byte charges include
requested object size and ordinary/shadow/xstate backing pages. They exclude
heap rounding/caches, page tables, user Process/Task metadata and user mappings;
this is not RSS or complete credential resource accounting. Admission uses one
short lock on creation/retirement/reclamation, never allocation or dispatch under
that lock. Per-credential limits and scalable interfaces follow in Stage 5.

Guest self-tests hold 160 unpublished Thread objects and 40 owners simultaneously
with the default H1 settings, then reclaim all charges. H2 and smaller budgets
use 96 threads. This proves removal of the old kernel object pools, not 160
simultaneously scheduled user tasks. Tests inject failure at object, ordinary
stack, xstate, shadow allocation and sealing preparation, plus owner-object
allocation; verify reservation rollback; and retain references across retirement
to prove admission charges survive failed reap. Host tests exercise the production
ledger's quotas, reserved kernel share, concurrent lifecycle transactions,
byte-overflow rejection and terminal internal-ID exhaustion. The pthread capacity
test now checks exhaustion/recovery within 256 handles instead of assuming the
old kernel limit of 128.

The scheduler steal test now explicitly wakes peers in bounded rounds while it
suppresses the source CPU's balance deadline. A single wake cannot be assumed to
scan every source with bounded peer assistance and unknown LLC topology. This
removes reliance on incidental MWAITX/VM wakeups; scheduler policy is unchanged.

Validation completed on the native KVM host (functional, unpinned runs; no
lifecycle performance claim):

- `make -j8 test`: host suite, including ASan/UBSan admission-ledger tests.
  Log: `build/task-stage1-final-host.log`.
- `make -j8 disk check-gpr`: image build and production instruction audit.
  Log: `build/task-stage1-final-build2.log`.
- `python3 tools/scheduler_qualification.py --policy eevdf --output <new-output-directory>`:
  1/4/16/32 CPUs, sparse six-CPU topology, group hints, reference clock/xAPIC/
  countdown/HLT, forced XSAVEC, and production ring-3 startup all passed.
  Exact commands and exit statuses: `build/task-stage1-final-qualification/manifest.json`.
- Four-CPU H1 with `host,migratable=off`, 4 GiB RAM and no cpu-pm opt-in passed
  through `keytest: ready>`; log `build/task-stage1-final-fallback2.log`.
- Four-CPU H2 and FIFO image/GPR/full-userspace tests passed. Build settings were
  `BUILD_DIR=build/task-stage1-h2 SCHED_POLICY=eevdf-shared` and
  `BUILD_DIR=build/task-stage1-fifo SCHED_POLICY=fifo`. Smoke used
  `--cpu host,migratable=off,enforce=on,topoext=on --cpu-pm --cpus 4 --memory 4096M
  --timeout 120 --expect 'keytest: ready>'`. Logs: `build/task-stage1-h2-smoke.log`
  and `build/task-stage1-fifo-smoke.log`.
- `git diff --check` passed.

Generated logs remain under `build/`; qualification output directories must be
new so previous evidence is preserved.
The 32-entry user-process registry, 128 timers per CPU, 256 pthread slots,
4,096-member H1 arithmetic bound and 1-GiB kernel VA window remain for later
stages. No 65,536-task capacity or lifecycle performance claim is made here.


## Stage 2 implementation record

Completed live registry integration and qualification on 2026-10-17. Sparse
31-bit PID/TID slots use sharded leaf locks, summary bitmaps, unpublished
reservations and non-wrapping generations. Installed directory storage remains
charged until quiescent teardown. Process and task lookups pin their objects
before releasing the leaf lock; directed signal delivery revalidates the TID
under task metadata ownership. A retired Task cannot be freed while a lookup
lease remains. Exec rekeys its surviving Task without reviving an old identity.

Parent relationships own Process references. Child/waitable-child and process-group
memberships use intrusive AVL indexes, and group IDs remain reserved after leader
exit until the final member leaves. Global/group traversal uses a creation
watermark, stable keys and one pinned result at a time; unpublished candidates
are skipped in bounded lock scopes. Concurrent membership removal can omit a
member, but numeric reuse cannot duplicate a newer incarnation. SysV undo records
are sparse, charged, indexed by process incarnation and retain their owner;
allocation and disposal happen outside set locks. The fixed 32-process registry
and fixed per-set undo rows are removed.

Validation: host ASan/UBSan index tests include 65,536 published entries, a
1,048,577-reservation directory boundary, terminal generations, allocation failure
and concurrent lookup/reuse; the intrusive membership index has randomized and
65,536-key ordered tests. A guest self-test creates/reclaims 65,536 **index
entries**, not live tasks. Initial testing found a test-only bootstrap stack
fault from a local index root; root storage now uses the charged heap.
`build/task-stage2-registry-qualification/manifest.json` records the passing
14-command H1 matrix, including 1/4/16/32 CPUs, sparse topology, group hints,
reference/xAPIC/countdown/HLT, forced XSAVEC and production ring 3. Guest tests
exercise 40 concurrent processes/undo owners, PID reuse, retained PGIDs, group
waits and reparenting across reuse. Existing signal/TLS/fork/exec/EFAULT wait tests
also passed. The atfork capacity test now exhausts admission within 128 children
rather than assuming failure below 40.

At the end of Stage 2, retirement still used BSP registry traversal,
and the timer queue still held 128 entries per CPU. Stage 3 below replaces both.
Later stages retain the H1,
VM, libc and per-credential accounting work.

## Stage 3 implementation record

Retirement now transfers the user Task creator reference from the off-stack
continuation into an intrusive queue on the finishing CPU. One ordinary pinned
worker per CPU (the existing bootstrap thread on CPU 0) drains at most 32 items
before yielding. Queue predicates and publication under short locks close parking
races without polling deadlines or a registry scan. These workers consume normal
kernel admission resources; deferred IRQ workers are not used for blocking frees.

The worker closes indexed TID lookup before testing outstanding leases. A held
lease leaves the creator reference parked on the Task; the final lookup release
requeues it under its retirement lock. Membership unlink is constant-time. All
stack, shadow, VM, file and IPC frees happen outside retirement/registry locks.
Clear-child-TID follows kernel-thread and shadow-stack reclamation, and the task
remains counted against its address space until those accesses finish. A separate live-task
count replaces the exit-time scan for the last executing sibling.

The last reclaimed task transfers its Process reference through finalization:
local VM/files/SEM_UNDO cleanup and reparenting, a queued BSP-only IRQ-controller
phase, then status publication on the originating CPU. The final reference owns
each queue transition. Publication rechecks the parent's auto-reap disposition;
reparenting handles already-zombie children, so neither requires a global retry
scan. This preserves wait-copyout claims and blocks PID reuse until identity
claims have actually disappeared.

CPU-local timers now embed AVL nodes, with a cached minimum and a full-width
(deadline, object-address) ordering key. Insertion/removal is logarithmic,
allocation-free and has no fixed population cap. The existing 32-expiration hard
IRQ budget, deferred callback ownership, cancellation quiescence and one-shot
clock/scheduler programming are unchanged.

Validation added in this stage:

- Host timer tests randomize insertion/cancellation, reject wrong-queue removal,
  and drain 65,536 equal-deadline entries, including UINT64_MAX deadlines.
- Kernel scheduler tests park 160 simultaneous timed sleepers on CPU 0 and verify
  queue population before expiration, then join and reclaim all of them. The
  separately bounded H2/low-admission configurations skip this population test.
- A targeted boot test retains a lookup-style Task lease across real kernel
  thread retirement, verifies cleanup postponement, releases the lease, and
  verifies requeue, stack/shadow reclamation and backlog drain. It uses an
  isolated process/task fixture and does not publish a synthetic user identity.
- The H1 matrix covers full userspace exit/fork/exec/signals and IRQ teardown at
  1/4/16/32 CPUs, sparse six-CPU topology, group hints, reference clock with
  xAPIC/countdown/HLT, XSAVEC, and production through the keyboard prompt.

The initial Stage-3 matrix passed at
`build/task-stage3-qualification/manifest.json`. The final matrix, including the
explicit held-lease test, is recorded at
`build/task-stage3-final-qualification/manifest.json`. Host checks are recorded in
`build/task-stage3-host-final.log`; GPR checks accompany matrix builds. These are
functional KVM results, not hardware performance or 65,536-live-task coverage.
Stages 4–6 still cover H1 arithmetic/VM scale, libc/accounting interfaces and final
population/benchmark qualification. Transitional admission defaults remain in
place; this stage does not raise the advertised task population.

## Stage 4 implementation record

H1 now uses an intrusive accounting AVL with ready/debt aggregate sums, weights,
counts and coordinate extrema. Delayed cleanup finds the fixed-point cutoff by
one tree descent and lazily clears the eligible prefix by a second descent.
For a candidate x, the sign of `sum_ready(w*(v-x)) + sum_debt(v>x,w*(v-x))`
is monotone and identifies the same final set as repeated minimum removal.
Cleared nodes retain their policy lifetime leases; parent links expose pending
ancestor clears, and wake/retire removes the retained membership before reuse.
Charging/reweighting is now logarithmic rather than constant-time; the tradeoff
removes population-sized cleanup and rebase work from scheduler lock scopes.

Ledger and runnable-tree coordinates use signed 128-bit absolute epochs with
64-bit relative API coordinates. Rebase checks cached extrema and advances an
epoch without visiting members. Relative coordinates remain bounded by 2^60;
maximum weight is 2^16 and the audited member ceiling is 2^20. Aggregate weights
therefore fit 36 bits, attach/reweight denominators fit 52 bits, and relative
weighted placement products fit 112 bits. Absolute epochs are bounded by 2^88,
leaving signed-128 headroom for aggregate sums; a full uint64 nanosecond lifetime
at the largest virtual rate consumes at most 2^80 ticks. Existing checked x86
DIVQ operations and fractional service carry remain unchanged. H2 keeps 128-task
admission and its separate accounting implementation.

Managed kernel VA now occupies sixteen PML4 branches (8 TiB), one per allocation
arena. Permanent PDPT ancestors are published before private roots exist; lower
PD/PT tables populate lazily and retire after shootdown acknowledgment. Sparse
extent reservations reuse the tested augmented region index, including guards
and cross-arena rollback. Ordinary arena search is logarithmic. Unusual
cross-arena searches checkpoint after bounded batches and revalidate intervals
after every lock drop. No window-sized bitmap exists.

Extent metadata currently costs one physical page per managed allocation; this
avoids recursion through the heap and is reclaimed with the extent. It is a
measurable footprint cost, not an unreported permanent metadata cache.
`managed_usage()` reports current reserved/backing/metadata pages and summed
per-arena VA high-water marks. These are not RSS or a simultaneous global peak.
Admission ranges now permit up to 2^20 threads/owners and 64 GiB of charged bytes;
conservative default budgets remain unchanged pending final scale qualification.

Validation: `build/task-stage4-models.log` contains passing host tests and exact
rational scheduler comparisons. `build/task-stage4-large-ledger.log` records a
100,000-transition independent debt oracle, 65,536-accounted-task H1 test, and
65,536-debt storm cleared in 34 tree visits, with ASan/UBSan. The full 14-command
H1 matrix passed in `build/task-stage4-qualification/manifest.json`, including
VM allocation failure/rollback, cross-arena reservations, CET/KPTI, shootdowns,
1/4/16/32 CPUs, sparse topology, group hints, forced backends and production.

## Stage 5 implementation record

The pthread registry is paged, with 256 records per lazily mapped page and a
bounded two-level free-page bitmap. Opaque handles use 20 slot bits and 44
nonwrapping generation bits (pthread ABI version 2). Registry pages remain until
process destruction to preserve generations and lockless current-thread lookup;
the raw-clone prefix is unchanged. Detached exit/detach queues intrusive cleanup
candidates; the helper waits for kernel completion and consumes candidates without
scanning live slots. Fork repairs the allocated pages and rebuilds free-page bits,
while retaining the caller's identity and the existing once/atfork ordering.

Resource interfaces provide inherited soft/hard process and creation-UID task/byte
limits. Existing charges retain their creation UID through credential changes.
This is intentional native ownership, not Linux current-real-UID migration.
Per-process authority then UID-account locking serializes reservations and changes;
allocation and last-reference destruction occur outside those locks. Hard limits
remain enforced for root, which alone can raise them. Global safety budgets and
kernel reserves continue to apply. Counts include internal pthread helpers.

Task charges survive off-stack/thread/shadow reclamation and Task destruction;
clear-child-TID follows their release. Global metadata and user shadow backing are
separate counters. Usage snapshots include reserved/live/retiring counts, peaks,
denials, managed VA/backing/extent pages and cleanup backlog. Cached frames and
permanent CET direct-map split tables explain retained physical backing. Snapshots
are not atomic across subsystems and charged bytes are not RSS. See
[userspace resource contracts](userspace.md#task-resource-limits-and-usage).

Tests exercise 512+ simultaneous pthreads, joined/detached reclamation, fork while
siblings sleep, stale handles and generation exhaustion. Quota tests cover tiny
thread/byte limits, rollback, eight competing creators for one remaining slot,
inheritance and hard-limit privilege checks. A separate 32-process race admits
exactly four grandchildren under a shared creation-UID cap and returns to baseline.
The stage-5 H1 matrix passed in `build/task-stage5-qualification/manifest.json`;
the added cross-process quota race passed in `build/task-stage5-uid-race-smoke.log`.
Final integrated qualification is recorded below.

## Stage 6 implementation and measurement method

`tools/task_scaling.py` builds immutable per-population images and records source
hashes, image hashes, host topology/memory/swap counters, CPU placement and guest
samples. It pins vCPUs and helper threads, then repeats pinning at a guest checkpoint
before measurement. `--compare-placement` alternates same-LLC physical-core,
split-LLC physical-core and same-LLC SMT placements across repeats. No concurrent
VM benchmarks are used. The capacity workload creates all requested pthreads,
checks TLS/identities, parks them, samples indexed directed signal lookup, releases
a runnable burst with four yields per worker, and verifies joined/detached charge
and runtime-mapping recovery. Additional workloads use up to 4096 simultaneous
deadlines and 256 separate processes with pipe handoffs. Fork repair with parked
siblings is tested at populations through 1024. These distinguish parked capacity,
runnable bursts, timed waits and separate-address-space costs.

Scale testing exposed two older linear ownership indexes: heap allocation owners
and user physical-frame references. Their fixed shards now hold intrusive AVL
indexes, retaining existing lock/lifetime rules while bounding search/removal.
Wait queues now unlink arbitrary timed/interrupted waiters in constant time.
A second bottleneck was VM reader wake-all on every writer release: teardown
streams repeatedly woke large populations that immediately blocked again. Reader
admission now chains one wake after each successful slow-path acquisition; a writer
closes the gate and its final release restarts the chain. This bounds each unlock's
wakeup work without serializing active readers. At 16K tasks, diagnostic joined and
detached wake/run/reclaim fell from 34/61 seconds to approximately 5.3/5.4 seconds.
Interrupted 64K profiling runs are retained as diagnostics, not final qualification.

H1/FIFO default safety budgets are now 4096 threads, 1024 owners and 1024 MiB;
large-capacity tests explicitly raise those budgets. H2 remains 128 threads/owners
and 64 MiB. Exhaustion regressions set explicit soft limits rather than depending
on small global defaults. The 32-CPU hardware limit is unchanged.

H2 successor assessment: merely growing its arrays is insufficient. Per-domain
rate recomputation, whole-population charging/sorting and affinity-flow workspace
would need incremental accounting, bounded eligibility maintenance and a separate
rational oracle before a scalable shared-LLC implementation could replace H1.
That is a separate scheduler design project; this work retains H2 as the bounded
comparison implementation. No million-live-task or NUMA-capacity claim follows
from the 2^20-member arithmetic and identity limits.

User page-table ancestors remain published until address-space destruction for
IRQ-masked nonfaulting futex reads. Unmap now moves the allocation hint back to
freed VA, so ordinary stack/TLS churn reuses those tables instead of extending
an empty-table frontier each round. Reuse tests check demand-zero contents and
cleared protection keys across incarnations. Arbitrary application-selected sparse
addresses can still retain empty ancestors until exit; reclaiming those requires
a separate reader-lifetime protocol. CET direct-map split tables are permanent,
bounded by physical-address coverage, and explicitly reported rather than treated
as leaked task storage.

### Final qualification results

Host: Ryzen 9 5950X, two eight-core LLC domains, 32 hardware threads; Linux
`7.2.10-waffle-xanmod1`, microcode `0xa20102b`, custom QEMU 11.1.2 with native
MWAITX passthrough. KVM uses `host,migratable=off,enforce=on,topoext=on` and
`cpu-pm=on`. Capacity runs use twelve physical cores split across both LLCs,
vCPUs pinned to `1–6,9–14`, helpers to `0,8,16,24`, and a 32-GiB guest. All
recorded capacity, placement and churn runs reported no host swapping.

`build/task-scale-qualified/manifest.json` records the final capacity ladder.
Both rounds at every population completed TLS/identity checks, directed lookup,
wake/run/retirement, charge recovery, timers and separate-process pipe handoffs.
Joined and detached rounds are shown separately; these are single-run capacity
measurements, not statistical estimates of a general workload's performance.

| Live application pthreads | Create p50, joined/detached (µs) | Directed lookup p50 (µs) | Wake/run/reclaim, joined/detached (s) |
| --- | --- | --- | --- |
| 256 | 380.8 / 386.4 | 2.53 / 2.37 | 0.08 / 0.07 |
| 1,024 | 389.7 / 392.6 | 2.69 / 2.77 | 0.34 / 0.28 |
| 4,096 | 396.2 / 399.7 | 2.85 / 2.85 | 1.26 / 1.22 |
| 16,384 | 399.7 / 402.6 | 3.04 / 3.09 | 5.24 / 5.36 |
| 65,536 | 401.7 / 398.2 | 3.17 / 3.32 | 20.58 / 24.65 |

At 65,536 application pthreads the process has 65,538 tasks including main/helper.
Peak physical use estimated as configured RAM minus free allocator pages is about
14.3 GiB (includes boot reservations; not process RSS). Global admission charges
are 13,185,547,008 bytes; user-shadow backing contributes 4,295,098,368 bytes.
First parked snapshot: managed reserved VA 2,218,180 pages, managed backing
2,086,983 pages, and extent metadata 381,661 physical pages. Extent metadata alone
costs about 1.46 GiB. `metadata_bytes` denotes metadata-ticket charges; Thread
charges bundle object/stack/xstate/three extent frames, so it is not a census of
all metadata. Do not sum overlapping charge and backing counters.

After both 64K rounds, process charges return to two tasks/402,208 bytes and
cleanup queued/held counters return to zero. Global charges plateau at 5,995,264
bytes and libc mappings at 2,387,968 bytes, including retained identity pages.
The final aggregate runqueue hold histogram has p99 at most 1,023 ns, with an
observed maximum of 160,164 ns; the maximum instrumented timer handler is 49,974
ns. These are cumulative guest wall-time observations, including VM descheduling,
not hard real-time bounds. The 100-ms idle sample adds one timer IRQ for its own
sleep deadline. A 4096-thread deadline storm completes; no 65,536-simultaneous-timer
hardware claim is made (the host timer model tests 65,536 members).

`build/task-scale-placement/manifest.json` records three alternating repetitions
per placement, four vCPUs and 4 GiB, using one immutable 4096-task image. Medians
of per-round creation medians and of each joined/detached cleanup batch are:

| Host placement | Create p50 (µs) | Joined cleanup (s) | Detached cleanup (s) |
| --- | --- | --- | --- |
| Same LLC, four physical cores | 199.3 | 0.700 | 0.728 |
| Split LLC, four physical cores | 224.5 | 0.850 | 0.893 |
| Same LLC, two cores/four SMT threads | 199.9 | 0.730 | 0.788 |

Same-LLC placement helps this lifecycle/VM-heavy workload; these samples do not
justify changing general placement policy or claim SMT equivalence for CPU-bound
work. The twelve-vCPU capacity profile has higher creation cost than these
four-vCPU profiles; isolate broadcast kernel shootdowns and shared-VM traffic in
a dedicated experiment before assigning a causal explanation or tuning defaults.

`build/task-scale-churn/manifest.json` records six alternating joined/detached
4096-task rounds at four CPUs/4 GiB. All rounds return to identical process bytes,
global charges (1,658,752) and runtime mappings (421,888), with zero queued/held
cleanup. Managed backing stabilizes at 563 pages and extent metadata at 185 pages
by round four. Permanent direct-map splits stabilize at 838 pages. The final
16-page free-frame difference is primarily a 14-page cache increase; frame caches
are bounded at 32 pages/CPU and empty heap slabs at eight pages/CPU. Empty user
page-table ancestors remain until space exit; ordinary churn now reuses their VA.

Final functional evidence:

- `build/task-stage6-final-host.log`: complete host tests, including ASan/UBSan,
  independent rational policy/debt checks, million-member accounting bounds,
  65,536-node timer/debt tests, heap ownership and resource rollback, plus disk/GPR.
- `build/task-stage6-qualification/manifest.json`: all fourteen H1 matrix commands,
  including 1/4/16/32 CPUs, sparse six-CPU topology, LLC group hints,
  reference/xAPIC/countdown/HLT, XSAVEC and production ring 3. Includes the new
  VM reuse and concurrent UID/process quota tests.
- `build/task-stage6-fifo.log`, `build/task-stage6-h2.log`: complete four-CPU
  userspace/IPC/VM/synchronization regressions and GPR checks for both policies.
- CPU-admission and deliberate VM-fault results are retained in
  `build/task-stage6-baseline.log` and `build/task-stage6-faults.log`.

Reproduction (choose new output directories; previous results are preserved):

```sh
make -j8 test disk check-gpr
python3 tools/scheduler_qualification.py --output build/task-scale-regressions
python3 tools/task_scaling.py --output build/task-scale-capacity-new \
  --populations 256 1024 4096 16384 65536 --cpus 12 --domains 2 --memory-gib 32
python3 tools/task_scaling.py --output build/task-scale-placement-new \
  --populations 4096 --cpus 4 --memory-gib 4 --compare-placement --repeats 3
python3 tools/task_scaling.py --output build/task-scale-churn-new \
  --populations 4096 --cpus 4 --memory-gib 4 --rounds 6
```

Remaining limits and follow-ups: 32 CPUs; configurable global admission budgets;
2^20-member H1/runtime arithmetic; intentionally bounded H2; process-count and IPC
object limits independent of pthread capacity. The measured maximum is 65,536
application pthreads, not 65,536 separate address spaces or millions of tasks.
Fork repair, process-wide termination and broadcast delivery still have work
proportional to their affected state. Futex buckets may still scan unrelated keys.
Potential next improvements are packed extent metadata, charged/bounded stack
reuse to reduce VM/shootdown work, indexed futex-key queues, and safe empty-user-
table retirement. None requires weakening CET/KPTI or reducing stack protection.
