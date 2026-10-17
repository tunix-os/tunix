# EEVDF accounting models and CPU-local policy core

Implemented 2026-10-16 as part of S3 of the [scheduler plan](scheduler-plan.md).
`tools/scheduler_model.py` contains executable exact-rational specifications for
the H1 CPU-local and H2 shared-domain candidates. `kernel/proc/fair_queue.cpp`
provides the allocation-free intrusive AVL eligibility index, and
`kernel/proc/fair_account.cpp` implements bounded integer CPU-local accounting.
`kernel/proc/fair_policy.cpp` now joins that ledger and two queue indexes into a
CPU-local policy with tested state transitions and an explicit ownership-lease
contract. These components are not wired into dispatch: the running kernel still
uses FIFO. Kernel Thread references, clock sampling and the context-switch adapter
remain integration work. The [comparison report](scheduler-comparison.md) retains the measured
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
an immediate preemption decision or a finite event. Runtime timer installation,
minimum service protection and remote IPI/rearm ordering remain adapter work.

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
dispatch remains FIFO, that boot establishes compatibility of this development
step, not execution coverage for either EEVDF candidate.

## Remaining S3 and integration gates

- Adapt the combined policy to kernel Thread ownership, off-stack handoff and
  the run-queue lock, preserving checked failures and the source/destination gap.
- Extend the local-fairness migration rule to runtime affinity, yield, sleep and
  thread-creation stress. Do not promise process/group fairness from per-thread
  weights alone.
- Implement the specified lease with real Thread references, including exit,
  wake-before-park, affinity changes and timed-wait cleanup.
- Derive one-shot events from charged execution; test delayed interrupts, IRQ
  attribution, second arrival, clock fallback, rounding and external wake storms.
- For H2, replace exponential rate enumeration, define shared-domain migration,
  and account simultaneous runners coherently before each membership decision.
- Integrate H1 first behind explicit policy selection. Add bounded LLC assistance
  after local accounting works, then compare H2 with the same pinned workloads.
  Retain FIFO and policy identification until correctness and overhead are known.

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
The VM still executes FIFO; integer policy execution is currently host coverage.

The subsequent combined-policy validation is retained in
`build/scheduler-policy-{regression,final,smoke}.log`: full host regressions,
the 23-test model/differential suite and combined-policy sanitizer tests, a
64-object GPR audit, kernel/image build and four-CPU KVM kernel/userspace boot
through `keytest: ready>`. That boot still executes FIFO; no H1/H2 performance
result or new SMP scheduling guarantee follows from it.
