# EEVDF accounting models and CPU-local policy core

Implemented 2026-10-16 as part of S3 of the [scheduler plan](scheduler-plan.md).
`tools/scheduler_model.py` contains executable exact-rational specifications for
the H1 CPU-local and H2 shared-domain candidates. `kernel/proc/fair_queue.cpp`
provides the allocation-free intrusive AVL eligibility index, and
`kernel/proc/fair_account.cpp` implements bounded integer CPU-local accounting.
`kernel/proc/fair_policy.cpp` now joins that ledger and two queue indexes into a
CPU-local policy with tested state transitions and an explicit ownership-lease
contract. The default `SCHED_POLICY=eevdf` runtime adapter now connects these
components to real threads; `SCHED_POLICY=fifo` retains the comparison policy.
An opt-in `SCHED_POLICY=eevdf-shared` kernel adapter is described in the H2 section below. See the runtime section
below for ownership, clock attribution and validation limits. The [comparison report](scheduler-comparison.md) retains the measured
FIFO baselines; these model results are correctness experiments, not performance
measurements or a reason to select an H1/H2 default.

## CPU-local reference

Each entity has a positive weight `w`, virtual runtime `v`, remaining physical
request `r`, and deadline `d = v + r/w`. The accounting set contains runnable and
current entities plus sleeping entities whose service debt has not expired.
Its weighted virtual time is `V = sum(w*v)/sum(w)`, with physical service lag
`L = w*(V-v)`. Select the smallest `(deadline, identity)` with `v <= V` among
runnable entities. Sleeping entities affect accounting but cannot be selected.

Charging elapsed service `dt` advances `v` by `dt/w` and subtracts `dt` from `r`.
Preemption and yield retain the unfinished request. Request exhaustion advances
the deadline from its previous boundary, including all crossed requests if an
event arrives late. Changing future request length does not renew the current
one. Changing weight preserves physical lag and the unfinished request, then
recomputes coordinates against the unchanged weighted average. Requests change
latency ordering; weights determine sustained service entitlement.

A sleeping entity forfeits positive credit. A negative-lag sleeper stays in the
accounting set until the other members' execution brings it to eligibility;
waking earlier retains both its debt and request. It contributes no selectable
node while sleeping. Once released, it rejoins neutrally on wake. This prevents
an immediate block/wake from erasing overservice. It does not provide group
fairness against an application creating many new threads: neutral new-entity
placement preserves existing lag, but each new thread still adds weight.

For migration into a populated destination with total weight `W` and pre-insert
clock `V`, placing the incoming entity at

```text
v_new = V - L * (W + w) / (w * W)
d_new = v_new + remaining / w
```

preserves its imported physical lag after inclusion changes the average. Raw
timestamps from independent queues are never compared. Source and destination
membership changes can change the other entities' local lag; this is not a
system-wide conserved entitlement ledger.

**An empty destination is a deliberate local-fairness boundary.** A
one-member weighted average always equals that member's runtime and cannot
represent nonzero imported lag. The current reference explicitly normalizes lag
to zero there while retaining the request. The integer candidate adopts that rule
and also retains unconverted fractional service. A 1,000-cycle migration test
verifies that moving through an empty queue does not renew the request or discard
that remainder. This is local fairness, not proof that arbitrary affinity changes
preserve a global entitlement. A future globally conserved debt or quota policy
needs a separately specified ledger; do not claim the stronger migration guarantee
from the original proposal. The SMP comparison must still include affinity abuse.

With stable membership, `V` advances by `dt/sum(w)`. A future eligibility crossing
for another entity therefore occurs after `(v_other-V)*sum(w)`. The model chooses
the earlier of request completion, an earlier-deadline competitor's eligibility,
and delayed-sleeper release. A sole accounted runnable entity has no periodic
fairness event. Membership and external wake/control events require reevaluation.
The model uses unlimited precision. Integer timer rounding is implemented below;
current/IRQ execution attribution remains runtime integration work.

## Bounded integer CPU-local ledger

`FairAccount` owns an intrusive accounting-membership list, a total weight, and
a signed 128-bit sum of `weight * integer_runtime`. Entity coordinates are signed
64-bit values bounded to `[-2^60, 2^60]`; deadlines must fit the same range.
One nanosecond of service advances virtual time by `65536/weight` ticks.
Weights are bounded to 1–65536, future requests to 1–1,000,000,000 ns, and a
ledger to 4,096 members. These are arithmetic admission limits, not selected
scheduler defaults or an increase to Tunix's current 64-thread capacity. Their
largest intermediate products fit signed 128 bits with ample headroom.

Per-entity division remainders carry service smaller than a virtual tick into
the next charge. Thus splitting a service interval into many charges produces
the same runtime, deadline, remainder and request budget as charging it once.
Overshoot crosses all completed requests using a remainder operation, without
looping once per expired request. Request changes affect only future renewals.
Reweighting retains pending fractional service, normalizing it under the new
weight. Placement rounds runtime upward and exported lag downward so migration
rounding cannot grant more credit than was imported. These membership operations
have bounded rounding errors; they are not exact rational debt conservation.

The weighted mean is rounded toward negative infinity, including when virtual
coordinates are negative. Eligibility compares the unrounded weighted sum to
`runtime * total_weight`, which agrees with integer-tree selection at the floored
mean. An ineligible stationary competitor's event is derived from its deficit
in that sum. The returned whole-ns interval allows for the executing entity's
unconverted remainder: it is conservative by less than two ns relative to the
integer ledger's continuous crossing. The caller must recompute after membership
changes and combine it with request completion and external events.

A sole accounting member has no relative runtime to preserve. Charging it resets
the common origin to zero while retaining modular request and service remainders;
even a `UINT64_MAX`-ns elapsed interval is representable. There is no requirement
for a fairness tick merely to prevent that case from overflowing. With multiple
members, explicit `rebase()` subtracts the floored mean from every runtime and
deadline in a rare O(n) pass. It preserves lag and ordering. All index translations
must happen within the same owning critical section; the combined policy below
performs that synchronization. Large spread cannot be repaired by translating an origin.

Failed mutations leave membership, budget, coordinates and sums unchanged.
Coordinate, quotient and output-range errors return false; nothing is silently
saturated or dropped. Contended runtime integration must rebase before exhausting
coordinate headroom, retire eligible delayed sleepers, and define explicit handling
for unsupported spans or unrepresentable exported lag. A caller must never treat
a rejected charge as successful accounting. The ledger intentionally exposes these
failures before a scheduling policy is allowed to depend on it.

Ordinary operations are O(1), require no allocation, and acquire no locks. The
caller supplies already measured elapsed service and owns serialization and
references. Accounting membership is independent of runnable or blocked state;
`remove()` does not free an entity. Native x86 `DIVQ` handles bounded 128/64
division after validating its quotient-overflow precondition. The freestanding
object has no unresolved compiler-runtime helpers and passes the GPR-only audit.
This is a functional arithmetic implementation, not yet a measured scheduler
hot-path optimization or an implementation of SMP ownership.

## Combined CPU-local policy

`FairPolicy` is a freestanding, externally serialized policy core. Its states are:

| State | Policy owns a lease | In accounting | Selectable index |
| --- | --- | --- | --- |
| Detached | No; caller owns migration/creation lifetime | No | None |
| Ready | Yes | Yes | Deadline-ordered ready AVL |
| Running | Yes | Yes | None |
| Delayed sleeper | Yes | Yes | Runtime-ordered delayed AVL, never selectable |
| Neutral sleeper | Yes | No | None |

One preallocated index node serves the mutually exclusive ready/delayed states.
The policy owns neither stacks nor heap allocations. Its lease is a caller
contract: the future kernel adapter must hold a real Thread reference before
admission. The host tests exercise membership and safe reclamation, not that
future Thread reference implementation. Neutral sleepers retain the lease until
wake, retirement or an explicit future transfer operation; removing expired debt
does not reclaim a task underneath the scheduler or call a callback under a lock.

`begin()` claims one eligible ready task and removes its selectable node while
retaining accounting. `stop()` accepts ready, blocked or retired dispositions and
must run only after the old stack is inactive. A wake racing an active park is
still handled by the runtime's existing `wake_pending` protocol: a running task
cannot be woken or extracted through this policy API. Ready requeue retains the
unfinished request. Blocking removes nonnegative-lag tasks from accounting;
negative-lag tasks enter the delayed index. Expiry removes only their accounting
membership, keeping the ownership lease. Wake retains unexpired debt or rejoins
neutrally after expiry. All-blocked sets release their delayed accounting through
cascading eligibility checks; no periodic timer is required to clean them up.

`extract()` accepts only ready tasks and transports physical lag plus the task's
existing request/remainder. It transfers the lease to the caller across the
unlocked source-to-destination gap. The adapter must hold that reference through
affinity/pin revalidation and admission or rollback; it must not release it at
source extraction. `retire()` withdraws any off-CPU task from all policy structures
before returning its lease for release. Running retirement uses `stop(retired)`.
Unique generation identities and off-stack publication remain caller contracts.

Every timestamped operation accounts current execution before changing membership.
Backward timestamps are rejected. A failed admission may therefore still charge
the current task up to the observed time; that service is real and is not rolled
back. A repeated observation at the same timestamp does not charge twice. The
actual adapter must supply a serialized, monotonic queue clock and settle IRQ/
switch-overhead attribution. The core does not read hardware clocks or send IPIs.

`observe()` returns a candidate, a preemption decision and a relative next policy
event. It keeps the current task if it still wins. Otherwise it requests handoff
without putting the active stack in a ready tree. Events include request completion,
an earlier-deadline competitor becoming eligible and delayed-sleeper expiry.
Prefix-runtime augmentation avoids scanning the ready queue for eligibility events.
A sole accounted runner returns no fairness event; a second arrival gets either
an immediate preemption decision or a finite event. This describes the strict
core; the runtime timer/IPI adapter and bounded protection extension are
documented below.

Rebasing translates both indexes in O(n) while preserving AVL structure and
augmentation; it does not reinsert every node. Normal insertion, selection,
wake, retirement and extraction use logarithmic index operations plus O(1)
ledger updates. Expiring k sleepers costs O(k log n), amortized across their
admissions; the ledger's finite capacity bounds a batch. Arithmetic failure
triggers at most one rebase/retry, then returns failure. Internal impossible
membership failures trap; no silent dropped task or allocation fallback exists.

## Shared-domain reference

Simply sharing the local queue is insufficient when several threads execute
simultaneously. H2 uses an independent fluid reference with feasible physical
service rates `rho_i`. Its constraints are:

- Each thread receives at most one CPU: `0 <= rho_i <= 1`.
- For every CPU subset `C`, the sum of rates of threads whose complete allowed
  mask is contained in `C` cannot exceed `|C|`.
- Weighted max-min filling increases unfrozen rates in proportion to weights,
  freezing threads when a per-thread or affinity-subset constraint becomes tight.

For example, weights `100:1:1` sharing two CPUs receive rates `1:1/2:1/2`, not
`200/102:2/102:2/102`. If weights `1:3` are confined to CPU 0 and weight `100` to
CPU 1, their rates are `1/4:3/4:1`. The oracle enumerates CPU subsets and rejects
more than eight CPUs. This intentionally expensive reference must never become
the production path; a scalable allocator or a narrower, explicitly specified
shared-domain policy is still required.

At each coherent event, all active entities accrue `rho_i*dt` of ideal service,
and each executing entity consumes `dt`. Physical lag is ideal minus consumed
service minus forfeited credit. The virtual fluid-completion deadline is
`time + (remaining-lag)/rho_i`. For fixed rates it stays constant through service
until request renewal. Weight, affinity and membership changes recompute rates
without resetting the unfinished request or negative lag. Unlike the local
delayed-accounting model, sleeping shared entities freeze debt outside the active
fluid set; this semantic difference must remain visible in comparisons.

Three counterexamples are executable regressions:

1. After two of three equal threads run for one unit on two CPUs, lag is
   `[-1/3, -1/3, 2/3]`. Selecting only nonnegative-lag work would use one CPU
   despite two available runnable threads.
2. A greedy CPU loop can put a flexible thread on CPU 0 and strand another
   thread confined to CPU 0, leaving CPU 1 idle. The reference uses augmenting
   paths to find a maximum matching while retaining higher-priority selections.
3. Borrowing overserved work and scheduling every subsequent eligibility
   crossing can produce a Zeno sequence: infinitely many events approach a
   finite time. The unprotected three-thread/two-CPU regression reaches a
   denominator exceeding 80 bits within 100 events while time remains below 3.

The experimental selection rule orders eligible threads by deadline, then fills
remaining usable capacity with debtors ordered by time until eligibility,
deadline and identity. A priority-ordered maximum matching enforces affinity and
exclusive execution. Existing CPU placement is preferred when possible. Borrowing
is an explicit departure from strict local EEVDF eligibility, not a claim about
Linux or FreeBSD's implementation.

Eligibility events have a positive minimum interval in the protected model;
request completion can still occur earlier. The test parameter defaults to
one-sixteenth of the smallest initial request, with no suggested hardware time
unit or production default. This removes the demonstrated internally generated
event sequence. It is not a complete wake-storm or timer-rearming protocol:
external arrivals, persistent service protection, rounding and bounded interrupt
overhead still need integration tests. Model progress and observed lag bounds
are not a general multiprocessor fairness proof.

## Intrusive production index

`FairQueue` orders nodes by signed `(deadline, identity)` and augments each subtree
with its minimum runtime. Both earliest eligible selection and minimum runtime
before a deadline boundary follow one AVL-height path. The latter supplies the
local candidate eligibility event without scanning every runnable competitor.
Insertion/removal are logarithmic and allocate nothing. No optional ISA, SIMD,
blocking operation or thread lock is needed inside the container.

The caller owns synchronization, node lifetime and accounting. Nodes and queues
cannot be copied. Keys are immutable while queued; detach before modifying them.
Wrong-owner removal, duplicate keys and duplicate insertion are rejected. Remove
every node before destroying it or its queue. Current threads and delayed sleepers
will need separate accounting ownership; the container alone does not solve that
lifetime problem. Signed coordinates must be rebased before overflow. Comparisons
avoid subtraction so signed extremes remain valid keys.

## Reproduction and results

```sh
make test-scheduler-model
make -j4 check-gpr disk
```

The first target is included in `make test`. It runs production-index tests with
ASan/UBSan and 23 rational/differential tests, retaining exact fractions, source hashes
and results in `BUILD_DIR/scheduler-model/results.json`. No generated artifacts
belong in Git. Running the Python suite without `--queue-oracle` explicitly skips
the production-index comparison.

Coverage includes 20,000 seeded AVL operations against a linear oracle, 8,192
ordered insertions/reverse removals, signed limits, membership rejection,
subtree/height invariants and logarithmic query-visit bounds. Another 1,200
seeded accounting snapshots compare rational selection with the production
index. They order-compress rational coordinates while preserving equality and
ordering: those snapshots test the index, **not fixed-point arithmetic**.

Separate differential tests now execute the production integer ledger through
1,500 service snapshots with mixed weights, request changes and rebasing, checked
against the exact rational model. The maximum observed physical lag discrepancy
is below 0.501 ns; this is an observed value, not a general bound for arbitrary
membership histories. Another 400 snapshots cover randomized reweights and imported
lag against the rational contracts. Every predicted eligibility event is checked
against all possible current members' integer advances. Sanitizer tests include
100,003 single-ns charges versus one combined charge, the full unsigned elapsed
range for a sole runner, invalid-owner and capacity rejection, failed quotient/
coordinate checks, and failed rebases with no partial mutation.

The combined policy matches the rational lifecycle model exactly across 2,000
two-thread snapshots whose coordinates are exactly representable. A separate
30,000-step seeded test mixes dispatch, park/wake, retirement/reinitialization,
weight/request changes, rebasing and migration between two domains; it checks
ownership/accounting counts and selection against a linear ready-set oracle.
Five hundred allocate/retire/free cycles exercise delayed and neutral sleepers
under ASan before continuing to use the ledger and queues. Targeted tests cover
failed admission after charging current execution, backwards time, active-task
extraction rejection, partial-request retention, second arrival and weighted
service. Index translation tests include signed-boundary rejection with no partial
mutation. These serialized host tests do not establish kernel SMP race coverage.

Local weights `1:2:7` receive exactly `100:200:700` service after 1,000 model
units for both equal and differing request lengths. Tests cover delayed sleep,
request retention, overshoot, reweighting, populated/empty migration and the
sole-runner event. All 343 three-thread/three-CPU affinity combinations check
fluid capacity and matching against an independent exhaustive assignment oracle.
Four shared scenarios run for 200 model units with exact capacity use and maximum
absolute lag at most `2/3` unit. Forty seeded mixed-weight/request/affinity cases
run for 100 units each; the observed worst absolute lag is `6/7` unit. These are
finite test observations, not universal lag bounds.

The kernel build passes the GPR audit with the new container compiled. A four-CPU
KVM boot reaches the keyboard prompt after kernel/userspace regressions. Because
dispatch remained FIFO at that development step, that boot established compatibility, not execution coverage for either EEVDF candidate.

## Remaining S3 and integration gates

The CPU-local adapter below implements the Thread lease, off-stack handoff,
queue-clock integration and initial one-shot event handling. Remaining work:

- Extend stress coverage for delayed interrupts, IRQ attribution, simultaneous
  remote wake storms and migration. Per-thread weights do not promise
  process/group fairness.
- Extend the implemented bounded LLC assistance with richer topology/affinity
  placement, then compare H2 with the same pinned workloads.
- Qualify the implemented H2 integer allocator, shared-domain migration and
  coherent running slots on larger and more diverse workloads.
- Retain FIFO and policy identification until correctness and overhead are known.

The current scheduler's off-stack handoff must remain the publication boundary.
A running entity remains accounted while absent from the selectable index;
off-stack requeue retains that membership, while actual migration exports lag
and transfers ownership. Sleepers retain a policy lease even after their debt
leaves accounting. Exit must withdraw that reference
before final retirement. No index removal may acquire a thread lock underneath
the queue lock; detached candidates still need the existing revalidation step.

Accounting must also catch up to each membership event before changing weights
or placing a newcomer. Merely charging a full dispatch interval on return to the
idle stack would place remote wakeups against a stale virtual clock. Integration
must therefore serialize current elapsed accounting with enqueue/dequeue, using
an explicit queue-owned timestamp and qualified clock contract. These are runtime
ownership changes. The combined policy now performs catch-up from supplied
timestamps; the kernel clock and reference adapter must enforce its preconditions.

Validation for the integer addition is retained in
`build/scheduler-integer-{regression,final,smoke}.log`: full host regressions,
22 model/differential tests, sanitizer arithmetic/container tests, the 63-object
GPR audit, kernel/image build and four-CPU KVM kernel/userspace boot through
`keytest: ready>`. The freestanding accounting object has no undefined symbols.
That integer-only validation used FIFO in the VM; it covered integer policy
execution only on the host.

The subsequent combined-policy validation is retained in
`build/scheduler-policy-{regression,final,smoke}.log`: full host regressions,
the 23-test model/differential suite and combined-policy sanitizer tests, a
64-object GPR audit, kernel/image build and four-CPU KVM kernel/userspace boot
through `keytest: ready>`. That boot still executes FIFO; no H1/H2 performance
result or new SMP scheduling guarantee follows from it.


## CPU-local runtime adapter

`SCHED_POLICY=eevdf` is the default. `SCHED_LLC_ASSIST=0` selects the original
`eevdf-local` adapter described here; assistance is now enabled by default as
`eevdf-llc`, described in the comparison report. `SCHED_POLICY=fifo` remains
available for experiments. Topology placement and H2 integration are described
below. Ordinary tasks use weight 1024 and a fixed 5-ms request; benchmark-only
construction can set other weights. There is no userspace weight API or burst adaptation.

Each per-CPU queue owns its policy and timestamp under the existing run-queue
lock. Remote admissions catch up current service before changing membership.
The timestamp is floored at the last queue observation to absorb qualified
cross-CPU clock skew. Charges include interrupt time, switch preparation/tail and
VM descheduling; they represent elapsed dispatch time, not host CPU residency.
An O(log n) AVL selects local work. An auxiliary intrusive ready list retains the
original affinity-filtered idle stealing. With assistance disabled, donor scans
and initial load-based placement are unbounded in CPU/task count. Assistance
bounds donor scans; initial placement still uses the original load scan.
Owned wakeups and yields preserve their CPU when affinity/pins permit, avoiding
an unnecessary placement scan. Migration exports lag under the source lock,
then admits at the destination after the unlocked affinity-revalidation gap.
No source lock is held while acquiring the destination lock.

A policy membership retains a real Thread reference through delayed and neutral
sleep, and through detached migration. Exit withdraws this lease on the idle
stack before publishing retirement. No active stack enters a selectable queue.
Wakeup, index insertion, auxiliary-list insertion and ready-state publication
share one queue-lock scope. Local claims remain lifetime-pinned while the queue
lock is dropped for Thread-lock validation.

Policy observations rearm one-shot deadlines for request/eligibility/debt events;
a sole accounted runner needs no fairness timer. Remote wakeups kick the owner
for reevaluation. Explicit yield still hands off, while involuntary checkpoints
reevaluate eligibility. Signal notifications, affinity exclusion and bootstrap
deferred callbacks retain required handoffs. The first integration boot exposed
that bootstrap dependency: suppressing a sole-runner handoff prevented an idle
continuation from delivering the timer callback that wakes its peer. The adapter
now preserves that handoff without introducing a periodic tick.

Reproduction:

```sh
make -j4 test disk check-gpr BUILD_DIR=build/eevdf SCHED_POLICY=eevdf SCHED_LLC_ASSIST=0
python3 tools/smoke.py --disk build/eevdf/images/tunix.img --cpus 4 --cpu-pm \
  --timeout 120 --expect 'keytest: ready>' --require 'policy=eevdf-local'
```

Full host tests and 1/4/16-CPU KVM boots through `keytest: ready>` passed,
including non-yielding xstate rendezvous/migration, timed waits and userspace
lifecycle/IPC/synchronization tests. A four-CPU `SELF_TESTS=0 SCHED_DEBUG=0`
production image also reached ring 3 and the keyboard prompt. Four-CPU
reference-clock/HLT fallback and default-FIFO regression boots passed too. Logs are under
`build/eevdf-*`. These establish initial integration coverage, not scalability
or an H1/H2 performance winner.

### Bounded dispatch protection experiment

The strict oracle remains the zero-protection policy. `FairPolicy::begin()` now
accepts an optional protection interval: selection still chooses an eligible
minimum-deadline task, then subsequent observations may defer a fairness event
until that dispatch has consumed `min(protection, remaining_request)` time.
The runtime exposes `SCHED_PROTECT_NS`; 50000 ns is the measured starting default
for default EEVDF, and zero retains strict preemption. FIFO ignores it.

Protection only delays an earlier policy event. It does not create a timer for a
sole runner, shorten a later request boundary, or discount execution. Every
membership event still catches up accounting and prunes eligible sleepers.
Repeated observations/wakeups cannot renew protection; elapsed time decrements
it, and late delivery saturates it at zero even across multiple request renewals.
Stopping ends that dispatch's protection. A later dispatch must pass strict
selection again; yielding does not reset the entity's request or service debt.
Signals, termination notifications, affinity exclusion and bootstrap deferred
work bypass fairness protection in the runtime adapter.

This intentionally departs from instantaneous EEVDF preemption, with at most one
configured protection interval of additional policy deferral per dispatch.
Interrupt-disabled regions and VM descheduling remain separate latency limits;
this is not a real-time guarantee or an SMP fairness proof. There is no userspace
control over the interval. Tests retain the 2000-transition exact rational oracle
at protection zero, and add protection expiry under repeated observations,
request caps, overshoot, sole-runner behavior, weighted service and protected
randomized lifecycle/migration transitions.

The initial trace disproved dispatch-start rejection as the main same-CPU
handoff cause: three measured samples had zero such rejections, but 598 positive
sub-50-us policy deadlines and 444 scheduler timer expirations. The first 50-us
protection trial eliminated those expirations and reduced median handoff time
from 10.61 to 6.43 us, before the timer-programming optimization below. These are
single exploratory runs; the interleaved matrix supplies the comparison data.

### Timer programming ownership

The local clock backend and APIC LVT mode are immutable after calibration. Set
that mode once, ordering xAPIC MMIO before subsequent TSC-deadline writes. The
timer core remembers the last programmed absolute minimum under owner-CPU IRQ
exclusion. An unchanged minimum needs no repeated APIC/MSR write. Interrupt
entry invalidates this cache before processing expirations: a one-shot was
consumed, possibly early due to rounding or the 100-ms maximum arm interval,
and the same absolute deadline must then be eligible for rearming. Initialization
starts invalid, so the initial disarm is still performed. Stale interrupts are
handled by the same invalidation/recomputation rule.

The boot timer test now repeatedly refreshes a deadline beyond the hardware arm
clamp, checking eventual delivery and cancellation. Existing periodic, queued
cancellation and timed-wait tests continue to cover event ownership. PERF_TESTS
reports actual program requests and unchanged-deadline reuses along with policy
checks, immediate decisions, dispatch-start decisions and short future events.
Counters are diagnostics, not a claim that each program request causes a VM exit.

## H2 flow allocator experiment

`tools/scheduler_flow.py` now supplies an alternative exact-rational allocator
for `SharedEEVDF`. It constructs a bipartite flow network: source-to-task edges
carry requested fluid rates, task-to-allowed-CPU edges cannot be cut, and each
CPU-to-sink edge has capacity one. Weighted progressive filling starts at the
next per-thread rate-one cap. An infeasible minimum cut supplies a smaller exact
filling level. At a feasible boundary, freeze capped tasks and tasks inside
tight capacity cuts; continue filling the remaining tasks.

The implementation uses the **largest** minimum source cut, computed as the
complement of residual reachability to the sink. Ordinary reachability from the
source misses tight bottlenecks after all source demands have been satisfied.
Largest cuts nest as the trial level decreases; assertions check strict nesting
on infeasible refinements and cap refinements by the number of graph vertices.
Every filling round freezes at least one task. Breadth-first augmenting paths
give a polynomial number of arithmetic operations, without enumerating CPU
subsets. Arbitrary-precision rational costs and allocation are still unsuitable
for the kernel; this is an algorithm experiment, not runtime code or a latency
guarantee.

`make test-scheduler-flow` compares exact output with the independent exhaustive
oracle for all 343 three-task/three-CPU affinity combinations and 600 seeded
random cases through eight CPUs. A 64-task/16-CPU overlapping-affinity case
checks total capacity, per-task caps, flow feasibility and task-order invariance.
One hundred membership/weight/affinity transitions compare complete shared
model state with both allocators. The runtime limit at that milestone was 16 CPUs;
the subsequent admission audit below raises it to 32.

The host prototype established these H2 implementation gates (the kernel
integration below now implements the first bounded version):

1. Port capacity allocation to bounded integer arithmetic and preallocated graph
   storage. Differential-test rounding against this oracle, including extreme
   weights, restricted masks and membership changes. Measure worst-case rebuild
   cost before allowing it underneath an IRQ-masked domain lock. Rate rebuilding
   belongs to membership/weight/affinity transitions, not every dispatch.
2. Add a shared ledger with one claimed running slot per CPU. At each coherent
   observation, charge every occupied slot through the same timestamp before
   changing membership or rates. Preserve physical lag and unfinished requests;
   use explicit bounded rounding/remainder rules. The single-CPU weighted-average
   ledger cannot simply be shared among multiple CPUs.
3. Separate requested assignments from actual execution. A remote preemption
   request leaves the old slot occupied and chargeable until its owner reaches
   the off-stack handoff. Never assign an active stack to another CPU, nor count
   an IPI as completion. Matching must respect these temporarily unavailable
   slots and migration pins. Publish changes before coalesced owner notification.
4. Differential-test handoff/wake/affinity/exit interleavings, stale notifications,
   delayed acknowledgements, borrowing and finite eligibility protection before
   adding an opt-in kernel adapter. No domain lock may span a context switch,
   synchronous RPC, allocation or acquisition of a Thread lock.

These gates preceded the H2 kernel implementation below. Broader H1/H2
qualification remains open. The existing model's event floor remains a specification
parameter; the CPU-local 50-us protection does not automatically establish a
correct shared-domain protection policy.

## H2 bounded integer core and kernel adapter

`SCHED_POLICY=eevdf-shared` now selects an opt-in shared-LLC kernel policy,
reported as `eevdf-shared`. H1 (`SCHED_POLICY=eevdf`) remains the default.
`SharedRates`, `SharedPolicy` and `shared_scheduler.inc` separate allocation,
accounting/selection and Thread/IRQ integration. Both fair policies use the
existing context, CET, KPTI and eager xstate switch paths.

### Integer affinity allocation

Rates use unsigned Q32 units of one CPU. Weights are 1..65536, requests are
1..1,000,000,000 ns, and a domain admits at most 128 tasks over at most 32 dense
CPU indexes. The allocator has preallocated residual-graph storage. It uses
weighted progressive filling with 16 extra fractional bits in each trial level;
per-task increments and cut-derived levels round downward. It freezes the
limiting cap/cut when the rounded allocation becomes feasible. Rounding can
leave small unused fluid capacity; actual dispatch remains work-conserving by
borrowing. Do not claim exact rate-sum conservation from these quantized rates.

Identical, disjoint affinity masks use weighted water filling without a graph.
For overlapping masks, identical masks share one flow vertex; the largest
minimum source cut includes the whole group, so this preserves the constraints.
Only actual domain CPU vertices appear in the graph. No CPU-subset enumeration,
allocation, floating point or unbounded recursion enters the kernel. Rate
rebuilding occurs on admission/removal, block/wake and affinity/weight changes;
ordinary ready/running transitions reuse the rates.

Differential tests execute this production C++ allocator against the exact
oracles: 343 exhaustive three-task/three-CPU affinity combinations, 1,000 seeded
random cases through eight CPUs, ten 64-task/16-CPU random cases, and four 128-task/32-CPU cases. Tests exhaust
small affinity cuts and sample large ones for capacity violations. The largest observed rate error
was `2.02587181994e-9` CPU; this is a finite-test observation, not a universal
bound. Sanitizers cover admission and full-capacity cases. The repeated
64-task/16-CPU overlapping-mask host case averaged about 26 us without sanitizers
and 40 us with them after grouping, versus roughly 1.2 ms with the original
unaggregated sanitizer build. These host timings are not guest IRQ-latency bounds.

Residual storage is a compact 128-task by 32-CPU flow array (32 KiB), plus
source/sink capacities and traversal vectors (38.8125 KiB total workspace).
Structural edges are computed on demand. Traversal scratch stays off boot/idle
and IRQ stacks; the flow routine uses a 72-byte compiled stack frame.
The adapter allocates it once, outside locks, only for actual multi-CPU LLC
leaders. Singleton bootstrap/unknown domains use the disjoint closed form and
need no scratch. Scratch is permanent after topology publication. Task membership
uses a 128-bit bitmap; CPU masks remain bounded to 32 bits by TLB/user-space
membership contracts. Matching and scratch allocation do not enter IRQ allocation
paths. H1 retains no unused H2 domain storage after linker garbage collection.

### Coherent service and asynchronous ownership

Each domain serializes a monotonic clock observation under its queued lock.
Per-CPU cache-line-separated nodes provide FIFO handoff and local spinning,
preventing repeated reacquisition from overtaking existing waiters. Nodes are
preallocated, IRQ exclusion pins their CPU ownership, and the one-domain-at-a-time
contract forbids nested reuse. Host descheduling can still delay a queued owner. It floors
qualified `clock::now()` at the previous domain observation. Every operation
charges all occupied CPU slots and accrues all active tasks' fluid service through
that same timestamp before changing membership. The observation includes IRQ,
switch preparation and host descheduling time; it is neither host residency nor
a claim of perfectly simultaneous physical TSC samples.

Physical lag is a signed 128-bit Q32-nanosecond value, admitted within `+/-2^90`
scaled units. All charging is checked before mutation; elapsed products and
rate-cross-multiplied ordering fit signed 128 bits within these bounds. Full
request overshoot is carried with a remainder operation. Preemptions, yield,
weight changes, request-length changes and migration retain unfinished requests.
Blocking forfeits positive credit and freezes negative lag outside the active
fluid set. Migration retains physical lag even into an empty destination; this
intentionally differs from H1's empty-queue normalization.

The selector orders eligible tasks by fluid deadline, followed by debtors ordered
by time to eligibility/deadline/identity. Priority-ordered augmenting paths avoid
stranding restricted-affinity tasks. The current adapter uses occupied-task
bit scans, an in-place O(n log n) heap sort and matching over at most 32 CPU slots; it
is not an O(log n) shared AVL implementation. Existing running placement is
preferred where the matching permits it.

A running slot is reserved **before** dropping the domain lock to acquire the
Thread lock. Desired assignments can request a remote handoff, but cannot clear
another CPU's slot or make that stack claimable. Charges continue until the owner
acknowledges on the idle stack. A ready stop enters `pending`, which stays in
accounting but is not selectable; `publish()` joins policy-ready and Thread-ready
publication in one lock scope. Blocked and pending tasks retain lifetime leases.
Detached cross-domain moves retain the same lease and recheck affinity/pins under
Thread ownership. Retirement removes policy membership before releasing the lease
and publishing final Thread retirement. Lock order remains Thread -> one domain;
no two domain locks, Thread-lock acquisition under a domain, allocation, synchronous
RPC or context switch occurs while holding a domain lock.

Once an owner observes a preemption to a ready task, that task retains its
destination through the asynchronous handoff. Replanning cannot repeatedly move
it before the owner releases its live stack. Dispatch consumes the commitment;
removal or incompatible affinity cancels it. Unaccepted desired assignments
remain freely replannable. This bounded dispatch-order constraint is separate
from running-slot ownership and is not the instantaneous exact matching model.

Each dispatch has non-renewing charged protection up to
`min(SCHED_PROTECT_NS, remaining_request)`, normally 50 us. Protected running
slots remain fixed during matching unless affinity excludes the CPU. A separate
50-us eligibility-event floor avoids the model's infinitely fine borrowing-event
sequence; it remains 50 us even if dispatch protection is configured to zero.
H2 with zero dispatch protection is therefore not the zero-floor exact model.
Signals/control requests and required bootstrap callback handoffs retain their
forced scheduling path. A domain whose entire active set fits its matching has
no periodic fairness event. Contending domains use one-shot request, useful
eligibility and balance events. Protection expiry alone does not arm a timer:
an earlier-deadline competitor must justify reevaluation. A balance deadline may
coalesce with an existing fairness event up to 50 us later, without moving its
original due time or indefinitely renewing it.

A domain guard publishes claimable-work hints before consuming its notification
mask and sending coalesced owner IPIs. Rate changes notify affected running CPUs even if
the selected task stays the same, so a newly competing task can install a finite
timer on a previously tickless CPU. Affinity changes also refresh running CPUs
in the old/new masks: unchanged fluid rates do not imply unchanged eligibility
events. Idle CPUs monitor their own published work
hint and retain the monitor/recheck/STI-wait sequence. Immutable topology is
installed after boot scheduler tests retire and before persistent workers start.
Early boot and unknown topology use singleton domains. Switching each boot map
entry holds its old domain lock; stale singleton observers cannot overwrite a
new domain's work hint. Published CPU-mask hints also cover that transition.

Within an LLC, one shared selectable set provides balancing. Across LLCs, one
source-owned 5-ms demand event per overloaded domain permits a bounded push;
idle CPUs can pull from one rotating outside peer. Each pass examines at most
four occupied movable members and moves at most one thread, with a 5-ms residence interval.
Destination comparisons normalize active-count hints by domain CPU count, with
whole-task hysteresis. These are stale hints, not capacity reservations or a
weighted cross-domain fairness theorem. Initial placement still scans the bounded CPU array, preferring idle physical
cores before idle SMT siblings. Any idle eligible CPU outranks loaded placement;
LLC preference can cost at most one extra runnable task when all eligible CPUs
are busy. SMT CPUs remain equal logical capacity; NUMA and heterogeneous-core
capacity are outside this implementation.

`SCHED_GROUP_LLC=1` enables process-owned CPU-sharded execution observations.
At most once per 100 ms they derive a decaying preferred LLC, used only as a
placement hint. Exec resets the hint; process lifetime owns its samples. This is
not hierarchical scheduling or a group service entitlement. Kernel-owner threads
are excluded. The option remains off by default; burst observations remain
telemetry and do not change weights or deadlines.

### Validation and remaining limits

`make test-shared-scheduler` runs the production allocator and policy tests.
Policy tests cover coherent multi-runner charges, exclusive claims, delayed
handoff acknowledgement, pending publication, sleep debt, populated/empty
migration, sole-runner timer suppression, weighted service and 30,000 seeded
interleaved slot operations. Full userspace boots also exercise real IRQ-return
preemption, migration pins, fork/exec/exit, signals, IPC, synchronization and CET.
The comparison report records VM configurations and measured costs.

This remains an experimental H2 kernel policy. It does not prove a universal lag bound
under arbitrary wake/affinity/weight histories, global process fairness, bounded
host descheduling, or scalability beyond current admission limits. Workspace
size, shared-lock contention, notifications and short-event frequency must be
included when comparing its service-distribution benefits with H1.
Flow/rebuild and domain-lock instrumentation compiles only for hosted tests or
PERF_TESTS; production retains no benchmark counter updates.
