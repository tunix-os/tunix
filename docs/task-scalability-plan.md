# Dynamic task and process scalability

Dynamic allocation/admission, indexed identities, queued retirement, intrusive
timers, H1/VA scaling and paged pthread registries are implemented. This document
records current contracts, qualification methods and remaining limits. The
[2026-10-17 AMD capacity results](historical_notes.md#amd-task-capacity-qualification)
are historical evidence, not N100 capacity or a million-task performance claim.

At boot, Tunix uses one eighth of managed RAM for the task-storage budget and
divides it by the default charged kernel thread footprint to size thread
admission. The arithmetic ceiling is the fair scheduler's supported population.
The process-owner allowance defaults to the same count. Linux likewise derives
its global thread ceiling by budgeting one eighth of boot RAM for kernel thread
stacks. Nonzero `TASK_THREAD_LIMIT`, `TASK_PROCESS_LIMIT` and `TASK_MEMORY_MIB`
override individual budgets for explicit experiments. Multi-CPU H2 domains
use the thread budget to size their solver scratch before publication. CPU-local
policies use discovered CPUs. H2 represents its CPU set with a 64-bit mask.
[Linux thread admission initialization](https://github.com/torvalds/linux/blob/v6.12/kernel/fork.c).


## Allocation, admission and lifetime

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
Public PID/TID reservations use the separate recyclable index below. Identity
exhaustion returns EAGAIN rather than panicking. Backing allocation
failure propagates ENOMEM through clone/fork, distinct from EAGAIN admission
failure. Unpublished cancellation refuses additional retained references.

These are admission budgets, not array sizes or a promise that every combination
fits available backing and the other configured limits. Counts include construction and
retirement backlog. User-origin objects cannot consume the kernel's reserved
share of 32 threads, eight owners and up to 4 MiB; kernel objects still obey total
budgets. The bootstrap owner is permanent and uncharged. Byte charges include
requested object size and ordinary/shadow/xstate backing pages. They exclude
heap rounding/caches, page tables, user Process/Task metadata and user mappings;
this is not RSS or complete credential resource accounting. Admission uses one
short lock on creation/retirement/reclamation, never allocation or dispatch under
that lock. Process and creation-UID accounting is described below.

Creation reserves identities/counts/bytes, prepares storage outside spinlocks,
then publishes initialized objects and owning references. Rollback releases every
unpublished reservation. Lookup pins, execution, scheduling, waits and cleanup
have distinct ownership. Logical exit, off-stack retirement, execution-resource
reclamation and final destruction are separate events. A metadata pin never
licenses access to already retired execution state.

## Indexed identities and relationships

Sparse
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

## Retirement and timers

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

## H1 accounting and managed VA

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
DIVQ operations and fractional service carry remain unchanged. H2 uses a separate accounting implementation.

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
Admission budgets are listed above; arithmetic ceilings are not practical
capacity guarantees.

## Libc registries and account interfaces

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

## Scaling mechanisms and measurement method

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

Heap allocation-owner and user frame-reference shards use intrusive AVL indexes.
Wait queues unlink arbitrary timed/interrupted waiters in constant time. VM
reader admission chains one wake after each successful slow-path acquisition;
a writer closes the gate and its final release restarts the chain. This bounds
unlock wake work without serializing active readers. Existing ownership and
locking rules still apply.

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

## Validation and capacity boundaries

Host coverage includes admission rollback, generation exhaustion, concurrent
lookup/reuse, 65,536 timer/index members, million-member arithmetic bounds,
65,536-member H1/debt cases and an independent rational debt oracle. Guest tests
cover held retirement leases, 160 simultaneous CPU-0 timed sleepers when admitted,
512+ pthreads, stale handles, fork repair, process/UID quota races, VM reuse and
exact charge recovery. Small H2/budget profiles explicitly skip populations they
cannot admit. Host index entries are not live guest tasks.

Use `make test`, `check-gpr` and `test-scheduler-smp` for the relevant functional
matrix, including forced backends, sparse topology and production ring 3. Capacity
experiments must separately measure parked tasks, runnable bursts, churn, timer
storms and multiple processes. Preserve source/image hashes, affinity, RAM/swap
observations and exact retained-cache accounting. Do not count generated IDs as
qualified live capacity or guest scheduled time as host residency.

On the N100, performance profiles use two vCPUs and sequential runs. Large
capacity ladders and same/split-LLC/SMT comparisons require a suitable host and
explicit memory/admission budgets. The historical 32-GiB/12-vCPU ladder is not a
current-host run recommendation. `tools/task_scaling.py --help` describes the
population, memory, placement and repeat controls; use fresh output directories.

## Remaining limits and follow-ups

Current limits include RAM-derived global admission budgets, 2^20-member
H1/runtime arithmetic, and process-count and IPC object limits independent
of pthread capacity. CPU-local storage and native affinity masks follow
discovery. The measured task maximum for this study is 65,536
application pthreads, not 65,536 separate address spaces or millions of tasks.
Fork repair, process-wide termination and broadcast delivery still have work
proportional to their affected state. Futex buckets may still scan unrelated keys.
Potential next improvements are packed extent metadata, charged/bounded stack
reuse to reduce VM/shootdown work, indexed futex-key queues, and safe empty-user-
table retirement. None requires weakening CET/KPTI or reducing stack protection.
