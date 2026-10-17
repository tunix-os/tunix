# MuQSS review and hybrid scheduler options

Research date: 2026-10-16. This supplements the [scheduler proposal](scheduler-plan.md).
The user subsequently approved comparing H1 and H2. The [comparison report](scheduler-comparison.md)
records the pinned FIFO baseline; neither EEVDF candidate has been implemented
or benchmarked yet. The research observations below remain unchanged.

## Sources and version distinction

Reviewed the author's 2016 design, 2026 announcement/discussion, and the revived
linux-ck release [v7.2-ck1](https://github.com/ckolivas/linux/releases/tag/v7.2-ck1),
which identifies its scheduler as MuQSS v0.31. GitHub's tag API resolved it to
`66626778f448eae758bc35a587552a3ec1555e2a`. Reference copies of MuQSS.c, MuQSS.h
and skip_list.h, fetched by that commit, are under
`build/research/muqss-v7.2-ck1/`; they are not part of Tunix source. Version-specific
source observations below concern this snapshot, not every historical MuQSS.

The [2026 author announcement](https://lkml.iu.edu/hypermail/linux/kernel/2608.2/00788.html)
describes renewed desktop/mobile/gaming work, configurable runqueue sharing,
P/E-core placement, I/O-time charging and attribution of kernel-worker work to
the originating task. It explicitly says scheduler cgroups remain stubs. This
is an out-of-tree design with a different scope from Linux mainline; its reported
goals are not measured Tunix results.

The [2016 author documentation](https://www.mail-archive.com/linux-kernel@vger.kernel.org/msg1260699.html)
explains the historical policy: order by scheduling priority and a deadline based
on common monotonic time plus a nice-dependent offset; retain unfinished slices
and deadlines across sleep, then renew them on expiry. It describes the design
as *earliest effective* virtual deadline first, loosely based on *earliest
eligible* virtual deadline first. The distinction matters: this is not Linux's
current weighted-service/lag eligibility test merely stored in another container.

In the [2026 author explanation](https://lkml.indiana.edu/hypermail/linux/kernel/2608.2/12085.html),
Kolivas separates policy, shared access to queues, busy/idle balancing and
high-resolution timer expiry. He argues that reproducing only the policy misses
much of the responsiveness benefit of shared queues. That is a useful hypothesis
for Tunix to test, rather than grounds to select a global queue without measurement.

## What the inspected code contributes

The [release source](https://raw.githubusercontent.com/ckolivas/linux/v7.2-ck1/kernel/sched/MuQSS.c)
contains configurable queue-sharing scopes, cache-locality-ordered queue search,
unlocked queue hints followed by locked revalidation, and different interactive
versus throughput-oriented selection paths. `earliest_deadline_task` can search
beyond a queue's first entry for affinity/SMT suitability. `time_slice_expired`
renews the deadline from `niffies`, a nice-dependent offset and optional resource
penalties. The high-resolution expiry path and the jiffies-related clock machinery
both exist: the release is not an entirely tick-free OS simply because slice
expiry can use high-resolution timers.

The [queue header](https://raw.githubusercontent.com/ckolivas/linux/v7.2-ck1/kernel/sched/MuQSS.h)
separates remotely inspected current-task hints onto a cache-aligned region and
stores topology-ordered queue/list pointers. The [skip-list header](https://raw.githubusercontent.com/ckolivas/linux/v7.2-ck1/include/linux/skip_list.h)
uses four fixed levels in this version, with intrusive next/previous pointers and
a cached best-key hint. Historical descriptions of eight levels should not be
presented as the current layout.

My assessment of the implications:

- A queue's first node is cheap to inspect, but a complete scheduling decision
  can still scan multiple queues and unsuitable tasks. Cost depends on queue
  count, affinity, lock contention and topology. Treat claims of constant-time
  selection as local-container claims, not a many-core worst-case guarantee.
- A fixed-height skip list does not establish unbounded O(log n) scaling or a
  deterministic logarithmic worst case. Benchmark the intended runnable counts.
- A skip list orders keys; it does not by itself solve EEVDF eligibility. An
  earlier-deadline entity can be ineligible. A plain head lookup would therefore
  change the algorithm or require additional search/index maintenance.
- Shared queues can reduce placement imbalance and give waiting work access to
  more consumers. They also concentrate synchronization and can move execution
  among cores more often. These are measurable tradeoffs, not a universal win
  for either queue organization.

## What changes in the Tunix recommendation

Retain EEVDF-style service accounting as the leading policy, but promote queue
organization from a minor implementation detail to a deliberate experiment.
The earlier per-CPU recommendation remains the initial implementation candidate;
it is no longer sufficient to dismiss shared LLC queues solely on anticipated
contention. Measure their latency benefit against that cost.

Separate four choices:

1. **Fairness:** eligible service and weights, including sleep and migration debt.
2. **Dispatch ownership:** per CPU, per core or per LLC queues.
3. **Placement:** topology, affinity, available capacity and locality preference.
4. **Notification:** one-shot policy events, wakeups and coalesced IPIs.

Useful mechanisms can cross these boundaries without mixing incompatible
definitions of virtual time. A shared queue does not require MuQSS's deadline
formula; an EEVDF policy does not require every balancing choice made by Linux.

## Hybrid candidates

| Candidate | Design | Expected advantage to test | Main risk |
| --- | --- | --- | --- |
| H1: per-CPU EEVDF with local peer assistance | Exact CPU-local fair selection; bounded peer inspection and pulls within an LLC | Improve tail latency and work availability without a shared dispatch lock | Stale hints, migration rebasing and insufficient balancing under adversarial load |
| H2: shared-LLC EEVDF | One dispatch/fairness domain per LLC, separate execution state per CPU | Remove intra-LLC queue placement imbalance; several CPUs can serve waiting work | Multi-CPU fairness accounting, affinity restrictions and lock/cache contention |
| H3: simple MuQSS-inspired deadline policy | Common-time deadlines, persistent budgets and configurable queue scope | Smaller policy, direct comparison of runnable urgency across queues | Different fairness/sleeper semantics and resource-control behavior |

**H1 is the recommended first candidate; H2 is the serious alternative.** H3 is
worth modeling if simpler policy becomes the dominant goal. Do not build all three
production schedulers before obtaining measurements. Keep the old FIFO baseline.

### H1: borrow dispatch-time balancing, preserve local fairness

At natural scheduling boundaries, inspect a small, rotating set of relevant peer
queues when pressure hints indicate useful work. Prioritize idle CPUs, then
imbalanced busy queues. Publish compact scalar hints such as migratable demand,
runnable-wait age and an overload generation; avoid a shared LLC-wide write on
every switch. Use hints to choose a donor, then lock/revalidate its real state.
Do not retain unpinned thread pointers in a lockless hint.

This borrows MuQSS's integration of selection and balancing but limits the search
to control many-core costs. It complements the previous demand-driven balance
deadline, which remains necessary when useful work cannot wait for a voluntary
scheduling boundary. A long-wait signal may relax locality or accelerate balance;
it must not erase service debt or bypass fair eligibility. Measure runnable wait
separately from time spent blocked and distinguish genuinely migratable work.

Most importantly, do not compare raw EEVDF deadlines from independent queues.
They have different virtual-time origins. Choose donors by physical-time pressure
and capacity signals, migrate with normalized lag/request rebasing, then apply the
destination's fair selection. A more ambitious cross-queue urgency comparator
would need its own model and proof. The common-time comparison in MuQSS is not
automatically transferable to local EEVDF virtual clocks.

Keep the current wait -> thread -> runqueue order and off-stack handoff. Detach,
own the candidate, release the source lock, validate under thread lock and publish
at destination. Do not port multi-runqueue locking from another kernel into this
protocol without auditing its callers.

### H2: treat shared-LLC EEVDF as a multiprocessor policy

A shared dispatch tree is appealing on compact LLC domains, but merely pointing
several CPUs at the same single-CPU EEVDF tree is insufficient. The model needs:

- Service accounting for all simultaneously running members, updated to a
  coherent observation point before an exact dispatch decision.
- A fair-share model respecting the fact that one thread cannot execute on two
  CPUs at once. For example, a dominant-weight thread cannot consume two full
  CPUs; remaining capacity must stay available to other runnable work.
- Selection among affinity-compatible candidates, including temporary pins,
  without allowing an unusable head entry to idle available CPUs indefinitely.
- Exclusive claiming of each thread, per-CPU request expiry and finite
  notification/rearm of running CPUs when shared membership changes.
- Defined treatment of SMT/heterogeneous capacity and normalized migration
  between LLC fairness domains.

Do not promise single-CPU EEVDF fairness bounds for this multiprocessor extension.
Initially model homogeneous cores, then SMT/capacity restrictions. Measure the
cost of coherent running-member accounting as well as tree-lock contention.
Keep a boot-selected queue scope for experiments; live switching adds avoidable
ownership and accounting complexity. A small per-core domain is an optional
intermediate experiment, not an assumption that SMT siblings have two full cores
of capacity.

### Use ULE-style observations without priority inflation

Borrow topology/affinity reasoning and the idea of observing execution versus
blocking patterns. If explicit latency hints are insufficient, use a conservative
burst estimator to select the *next* EEVDF request length within bounds. Short
bursts can get shorter requests; sustained compute can use longer ones. Keep CPU
weight and accumulated service debt unchanged, and apply changes only at defined
request boundaries. Preserve an off switch and hysteresis.

This is a proposed Tunix adaptation, not a claim that ULE uses EEVDF. It avoids
combining a sleep-driven priority boost with a second eligibility credit. Begin
with fixed requests and optional bounded hints; add automatic inference only if
mixed-workload latency tests show a benefit exceeding context-switch overhead.

## Ideas to retain, defer or reject

| Idea | Recommendation for Tunix |
| --- | --- |
| Persistent service budgets across interruption | Retain; yield/preemption must not mint free service |
| Cache-aligned remote hints and locked revalidation | Retain; scalar hints affect optimization, not correctness |
| Selection-time peer assistance | Add as a bounded H1 experiment; keep guaranteed progress events |
| Shared LLC dispatch | Test as H2 rather than rejecting or adopting without data |
| Skip-list container | Defer; an augmented balanced tree directly supports EEVDF eligibility and deterministic bounds |
| Sleeping-task deadline retention as a second boost | Do not layer onto EEVDF lag rules; choose one consistent policy |
| ULE-like automatic interactivity priority | Prefer bounded request-length adaptation, conditional on evidence |
| Unprivileged pseudo-realtime or strict idle classes | Separate project: budgets, dependency inversion and admission need design |
| I/O time added directly to CPU debt | Defer; disk occupancy and CPU execution are different resource contracts |
| Client-attributed service work | Useful future telemetry/quotas, with trusted identities and exactly-once accounting |

For userspace services, record requester and actual executor distinctly. Later
resource accounting must not both charge full execution to a client and penalize
the shared server's unrelated clients, or let clients nominate victims for charges.
Do not introduce resource cross-charging into the initial fair scheduler.

All variants remain tickless and preemptive: reevaluate on actual state changes,
arm one-shot events for the next required decision, and retain a finite progress
path under load. MuQSS's timer ideas reinforce this direction. No periodic scan
of all queues is required, and borrowing queue sharing does not justify polling.
MWAITX/WAITPKG remain wait mechanisms, independent of queue policy and fairness.

## Changes to experiments and implementation gates

Extend S1/S2 from the main plan with per-LLC queue-pressure and runnable-wait
telemetry. In S3 build a CPU-local fair-policy oracle first, then a separate
multi-CPU domain oracle before attempting H2. S4/S5 should test H1 peer assistance
independently of process aggregation, so one cannot hide another's regressions.

Compare these controlled configurations:

1. Existing FIFO and topology-aware FIFO baselines.
2. Per-CPU EEVDF with existing proposed hierarchical balancing.
3. The same policy plus bounded LLC peer assistance (H1).
4. Shared-LLC EEVDF (H2), only after its multiprocessor model passes.

Hold weights, request policy, topology and workload constant where semantics
permit. Separately vary queue scope and burst adaptation; do not label several
simultaneous changes as one MuQSS-inspired speedup. Model H3 first if needed;
different nice semantics make equal numeric nice values an invalid fairness
comparison unless effective service shares are matched.

Add deliberately uneven busy queues, affinity-constrained head entries, an old
waiter behind short fresh work, a slow and fast consumer in one LLC, sleep/yield
abuse, fork bursts and mixed-weight saturation. Retain streaming, cache-sharing,
IPC fan-in and SMT interference tests. Include the transition from a sole runnable
thread with no timer to contested execution, and the last competitor leaving.

Measure end-to-end p99/max latency, runnable-wait age, service-share error, useful
throughput, migrations, queue-lock hold/contended time, hint cache-line traffic
where measurable, and IPIs/timer work. Check scaling across physical cores and
LLCs, not only logical CPU count. Shared-queue results from one lightly loaded
domain cannot establish many-domain scalability. Use pinned host placement or
bare metal for physical-locality claims.

Select H2 only if its end-to-end latency benefit survives contention and affinity
tests with acceptable throughput/service fairness. Keep H1 if it captures most
of that benefit with lower synchronization cost. Threshold tuning follows this
architectural comparison; neither outcome requires importing a complete foreign
scheduler or adding a large user-visible tuning interface.
