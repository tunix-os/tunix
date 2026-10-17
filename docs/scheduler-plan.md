# Tickless SMP and LLC-aware scheduler proposal

Status: research proposal with implementation updates, 2026-10-17. CPU-local
EEVDF is now the default; shared-LLC EEVDF remains experimental. Parameters such as request lengths, migration hysteresis and scan
budgets remain tunable; this proposal chooses mechanisms and invariants first.
The recommended direction is per-CPU EEVDF-style fair scheduling plus hierarchical
CPU placement and bounded LLC affinity. Implement topology and measurement first.

The [MuQSS review and hybrid options](scheduler-muqss-review.md) extend this
proposal following the user's request to compare linux-ck before choosing a
policy. The leading candidate combines CPU-local EEVDF with bounded LLC peer
assistance; shared-LLC EEVDF is a serious experimental alternative requiring a
separate multiprocessor accounting model. The user has approved beginning the
H1/H2 comparison; the [pinned baseline report](scheduler-comparison.md) records
the implementation and measurements. Both variants are integrated.
The [accounting model report](scheduler-model.md) records the accounting contracts
and counterexamples that constrain integration.

## Original Tunix baseline (before scheduler implementation)

Reviewed `kernel/proc/thread.cpp`, `internal.hpp`, `preempt.cpp`, `wait.cpp`,
`kernel/irq/timer.cpp`, `kernel/tests/scheduler.cpp`, and the CPU/SMP/clock headers.

- Each CPU owns a FIFO, queue lock, current thread and idle continuation.
  `placement` scans allowed CPUs by runnable count on every enqueue, including
  requeue after preemption; ties favor the previous CPU. Idle stealing scans CPUs
  in index order, then scans a donor's FIFO for an eligible unpinned thread.
- Competing threads receive a 5-ms scheduling deadline. A sole runnable thread
  has none. The timer core programs the earliest software-timer, reference-clock
  maintenance or scheduler deadline. This is already an event-driven foundation.
- Every enqueue kicks its destination; local kicks request rescheduling and
  remote IPIs are coalesced. The handler requests preemption without comparing
  the current thread to the newly runnable work.
- Wait queue -> thread -> run queue is the lock order. Dequeue removes a candidate
  before acquiring its thread lock. The old stack becomes runnable only after
  switching to idle; wake-before-park records intent. Timed waits pin migration
  through owner-CPU timer cleanup. These are correctness mechanisms to retain.
- Production has no weighted service accounting; execution statistics are
  diagnostic. SMT/LLC topology is now decoded and validated, but placement still
  ignores it. Limits are 16 CPUs,
  64 threads and 32 kernel process groups; CPU mask widths vary across subsystems.

Improve this incrementally. Changing FIFO order alone will not fix placement,
unnecessary context switches or global scans. Conversely, cache-aware placement
alone will not provide weighted fairness under sustained contention.

## Research and version boundaries

These notes distinguish merged work, source behavior, proposals and our own design.
Primary sources were reviewed on 2026-10-15; mutable documentation/main branches
must be rechecked when implementing. No benchmark numbers from another OS are
predictions of Tunix performance.

Linux 7.2 adds cache-aware balancing to co-locate related threads within an LLC.
The June merge also includes SMT-aware asymmetric-capacity work and cache-local
scheduler metadata allocation. This is a placement/balancing layer, not a
replacement for fair queue selection. See the [June 15 scheduler merge,
2cbf335f8ccc](https://git.zx2c4.com/linux-rng/commit/?id=2cbf335f8ccc7a6418159858dc03e36df8e3e5cf).

The [v7.2 fair scheduler source](https://raw.githubusercontent.com/torvalds/linux/v7.2/kernel/sched/fair.c)
uses a preferred LLC with capacity/imbalance checks and hysteresis; generic
balancing can override locality under pressure. The [May author cover letter](https://lists.openwall.net/linux-kernel/2026/05/13/2411)
explains over-aggregation concerns and using NUMA fault statistics instead of RSS
as a footprint estimate. Tunix has no equivalent working-set estimator: reserved
virtual bytes, resident bytes and actively reused cache lines are different.

Later fixes are essential reading. The [September 10 author report](https://lists.openwall.net/linux-kernel/2026/09/10/2510)
describes mismatched runnable accounting, lost migration intent and cache-stat
use-after-free during address-space replacement. The [September 27 merge,
673dab7eac16](https://git.zx2c4.com/wireguard-linux/commit/include/linux?id=673dab7eac1618b6622bbee9eb2aaa47817631e3)
records fixes including independently retained cache groups, kernel-thread
exclusion and LLC capacity refresh across hotplug. These are post-7.2 lessons;
do not attribute them all to the initial release or assume every stable tree has
them. Tunix should start with independent group lifetime and explicit counters.

The [August PR_SCHED_CACHE grouping/control document](https://lists.openwall.net/linux-kernel/2026/08/28/1943)
is labeled RFC. Its cross-process grouping is useful design input, not evidence
of a stable Linux 7.2 userspace API. We should not expose its ABI speculatively.

[Linux EEVDF documentation](https://kernel.org/doc/html/latest/scheduler/sched-eevdf.html)
separates fair-service eligibility from virtual deadline order and explains
sleep-debt handling. Short requests can improve latency while weights determine
long-term service. Virtual deadlines are not real-time completion guarantees.

[FreeBSD ULE source](https://raw.githubusercontent.com/freebsd/freebsd-src/main/sys/kern/sched_ule.c)
provides per-CPU queues, topology-aware CPU selection, stealing and affinity,
with priority/interactivity mechanisms and clock-driven accounting. Borrow the
placement/queue separation; do not transplant clock-tick accounting into Tunix.
The [ULE author paper](https://papers.freebsd.org/2003/jeff-ule_scheduler/)
is historical rationale, not a description of every current detail. A
[February 2026 FreeBSD developer discussion](https://lists.freebsd.org/archives/freebsd-hackers/2026-February/005666.html)
also discusses fairness/nice concerns and improving scheduler/runqueue separation.
That discussion is not a claim that FreeBSD has replaced ULE with EEVDF.

[Linux NO_HZ documentation](https://www.kernel.org/doc/html/latest/timers/no_hz.html)
distinguishes idle tick suppression from single-runnable-task tick suppression.
Tunix can preserve both without importing Linux's RCU/housekeeping architecture.
Time accounting and load decay need elapsed-time updates; they do not require a
periodic scheduler tick. One-shot preemption and demand-driven balancing events
are compatible with tickless operation.

## Policy options

All options share topology discovery, per-CPU ownership, affinity enforcement,
event-driven accounting, bounded balancing and the existing switch machinery.

| Option | CPU-local selection | Strength | Cost/limitation | Use |
| --- | --- | --- | --- | --- |
| A: topology-aware round robin | Existing FIFO with persistent service budget | Smallest change; isolates placement benefits | Weak latency differentiation and no weighted fairness | Baseline and early rollout checkpoint |
| B: weighted virtual runtime | Pick minimum normalized service from an ordered tree | Clear fairness model, smaller policy surface | Wake placement and sleeper credit need care; latency and fairness less independently controlled | Reasonable smaller permanent design |
| C: EEVDF-style fair service | Earliest virtual deadline among eligible entities | Separates share from latency; explicit service debt | More accounting/tree/migration/sleep invariants | Recommended destination |
| D: ULE-inspired feedback priorities | Bitmap priority queues with measured run/wait history | Cheap queue operations; responsive interactive policy | Heuristics and fairness harder to explain; needs tickless adaptation | Alternative if constant-time selection dominates measurements |
| E: MuQSS-inspired common-time deadlines | Priority/deadline ordering and persistent budgets, configurable queue scope | Simple urgency ordering and shared access to waiting work | Different service/sleep semantics; cross-queue selection and sharing have scalability costs | Model if simpler policy becomes the priority |

Recommendation: use A as a controlled placement milestone, then implement C
against a pure reference model. Do not implement B and D as production detours
unless measurements or policy complexity justify changing direction. MuQSS makes
the case for testing shared dispatch more seriously: a queue per LLC can reduce
placement imbalance, while concentrating synchronization and potentially weakening
private-cache affinity. Compare CPU-local queues with bounded peer assistance
against shared-LLC dispatch using the separate accounting model and measurement
gates in the hybrid review. Do not infer the winner from lock costs alone.

## Topology and capacity

Discover topology on every admitted CPU using supported vendor CPUID topology
and deterministic cache enumeration. Build immutable boot-time records for logical
CPU, SMT siblings, physical core, LLC identity/size, package and optional NUMA
node. LLC is the last shared data/unified cache, not necessarily L3. Do not infer
it from CPU model names, dense CPU indexes or a presumed CCD layout.

Validate sharing masks, sparse APIC IDs, cache sizes and agreement between CPUs.
For missing/inconsistent data, keep scheduling functional with flat balancing
and no speculative shared-cache affinity. Group masks must contain only online,
admitted CPUs. Guest topology describes virtual CPUs; it is not proof of host
cache placement. These distinctions follow the concerns described in the
[Linux x86 topology documentation](https://docs.kernel.org/arch/x86/topology.html).

Use physical-core availability separately from logical-CPU availability. Prefer
an idle whole core when the alternative is an SMT sibling competing for resources,
subject to queue delay and locality. SMT threads are not independent full cores.
Leave a capacity field for heterogeneous CPUs; use equal capacity until a reliable
platform description/measurement supports differences. Do not derive capacity
from TSC frequency. Capacity and affinity concepts are distinct in
[Linux's capacity-aware design](https://docs.kernel.org/scheduler/sched-capacity.html).

Build domain-local masks and bounded candidate iterators, inspired by the hierarchy
in [Linux scheduling domains](https://docs.kernel.org/scheduler/sched-domains.html).
Do not require a single perfectly nested cache/NUMA tree when hardware relationships
differ; retain explicit masks. NUMA placement initially only uses known topology;
memory migration and automatic page placement remain separate work.

Before testing all 32 logical CPUs of the user's stated 5950X configuration,
audit masks, shootdown acknowledgements, storage and shift operations together.
Introduce one CpuSet abstraction across scheduler, VM and IPI users; never only
raise `max_cpus`. Grow thread capacity with bounded allocation/accounting as a
separate preparation step so oversubscribed tests are possible. Do not embed large
per-thread/per-CPU matrices without an explicit resource budget.

## CPU-time selection and accounting

For option C, each runnable thread has weight `w`, virtual runtime `v`, request
length `r` in execution time and virtual deadline `d`. With reference weight `W0`:

```text
v += charged_execution_ns * W0 / w
d = virtual_request_start + r * W0 / w
eligible when v <= queue_virtual_time
select the eligible entity with the smallest d
```

This is the proposed model, not a verbatim port of Linux. Define queue virtual
time and lag conservation in the reference implementation, including the current
entity, insertion/removal and empty queues. Use fixed-point/integer arithmetic,
checked bounds, rebasing and documented rounding; production remains GPR-only.

Use an intrusive balanced tree ordered by deadline with subtree minimum virtual
runtime to prune ineligible subtrees. Include current separately in accounting
and selection comparison. Target O(log n) insert/remove/select with no hot-path
allocation; host-test against a slow exhaustive oracle. Keep algorithm metadata
separate from wait, process-membership and execution-lifetime links.

Account at dispatch/deschedule, block/wake, yield, request expiry and migration.
Charge execution across syscalls; subtract measured hard-IRQ time from the task's
fair-service counter, while retaining separate scheduled-wall diagnostics. Do
not add new state-saving overhead to IRQ entry solely for policy accounting.
Guest descheduling by the host remains a measurement limitation unless reliable
steal-time accounting is implemented. Weights share CPU time, not guaranteed
instruction throughput across heterogeneous cores.

Preemption or yield must not create a fresh free request. Keep unfinished service
and debt across these events. Wake placement may provide bounded latency benefit
but short sleep loops must not erase negative lag. Compare two explicit debt
representations in the model: retained ineligible accounting entities versus
stored lag with a proven rebasing/decay rule. Retained accounting entities must
never be selectable or counted as physically runnable. The choice is an S3 policy
specification task; do not ship an ad hoc clamp as if it proved EEVDF fairness.

Migration carries normalized service/lag and unfinished request, then rebases
against destination virtual time; raw virtual timestamps from two queues are
not comparable. Fork cannot mint unbounded service credit; exec keeps the
thread's accumulated CPU-service history. Changes in weight/request length take
effect through an explicit accounting transition. User latency hints are bounded
and cannot increase weight or override affinity without the appropriate authority.

Initial fairness is per thread. Process/service group shares are a later optional
hierarchy; otherwise an application with many runnable threads gets more aggregate
CPU than a single-threaded application. Document this explicitly. Kernel workers
retain affinity and fair progress; do not give every kernel or IPC service thread
unbounded priority. Real-time admission, deadline reservations, priority
inheritance/proxy execution and user-controlled scheduler code are separate work.

## Placement and balancing

Keep requeued/preempted threads local unless affinity, capacity or measured
imbalance justifies movement. Wakeup placement considers a bounded candidate set:
previous CPU, a useful waker CPU, idle cores/CPUs in the preferred LLC, then less
loaded eligible CPUs outside it. Hard affinity and temporary migration pins take
precedence. Waker proximity is a hint, not an unconditional same-CPU handoff.

Estimate queue delay using runnable demand, execution/utilization history and
CPU capacity; runnable count remains a cheap fallback. Prefer idle cores before
busy SMT siblings when appropriate. Apply a cache-locality preference only while
its expected delay penalty stays bounded. An idle remote core can be better than
a congested local LLC. Initial candidate ranking can be explicit comparisons;
there is no need to invent a universal weighted cost formula yet.

Start with per-thread previous-CPU/LLC affinity. Add related-thread aggregation
only after topology placement is measured. A reference-counted scheduling group,
independent of `user::Space`, owns a preferred LLC and sparse/sharded runtime
observations. Each member retains it through exec/exit transitions; stats readers
also hold valid lifetime. Same-address-space threads are a useful initial hint,
not proof of shared working sets. Do not aggregate unrelated kernel workers.

Maintain CPU-local samples and lazily decay them by elapsed time, with a bounded
group refresh elected once per observation window. Do not take a shared group
lock or write a single LLC-wide counter on every context switch. Queue-local
publication counters must distinguish queued, running, delayed-accounting and
migratable entities. LLC summaries can be slightly stale placement hints; queue
ownership and final selection must be exact.

Back off aggregation when group demand exceeds usable cores/capacity or queue
delay rises. Preserve a diagnostic disable knob. Resident bytes are at most a
coarse pressure hint, never a working-set measurement. Keep streaming and
independent-worker workloads in the regression set. Cross-process service/ring
affinity can later use an explicit capability-controlled group handle or bounded
waker/wakee history; do not retain arbitrary IPC object graphs in the scheduler.

Balance at wake/fork, when a CPU becomes idle, and after bounded contention-driven
deadlines. Search the local LLC first, then expand. Bound CPUs and candidate
threads inspected, rotate donors, and track migratable load to skip pinned-only
queues. One move or small batch per attempt is sufficient initially. Hysteresis,
minimum useful residence and failed-balance escalation prevent bouncing while
ensuring locality cannot strand runnable work indefinitely.

Idle stealing alone is insufficient: uneven busy queues also need rebalancing.
While actual contention/imbalance persists, arm a one-shot balance deadline on
an elected active CPU per domain. Refresh by elapsed time, reschedule only while
needed, and cancel when there is no useful balance work. This is not an always-on
periodic tick. No global scan, task allocation or long balancing loop runs in a
hard IRQ. Pending work must have a guaranteed execution path and bounded delay
even when every CPU is executing CPU-bound userspace.

## Tickless preemption and wake notification

The hardware event remains the minimum of independent deadlines:

```text
next_event = min(software_timer, reference_clock_maintenance,
                 fair_policy_event, demand_driven_balance_event)
```

The fair-policy event includes request completion and, when required, the time
an earlier-deadline competitor becomes eligible. Sleeping wakeups are external
events. Recompute after queue membership, weight or placement changes. If there
is only one eligible runnable workload and no pending policy transition needing
attention, omit the fairness timer; specifically, a CPU with only one runnable
thread needs no periodic quantum. An ineligible competitor may still need a
future eligibility event. Virtual-deadline ordering is not itself a wall-clock
timer value; derive elapsed time using the queue's service-rate model.

Separate 'reconsider policy/rearm event' from 'switch now'. On local wake or a
remote reschedule IPI, update current accounting and evaluate the candidate. Keep
running if it still wins; otherwise request the existing safe preemption path.
Use a bounded minimum service/protection interval to limit wake storms, without
allowing indefinite starvation. Signals, termination and forced-affinity changes
remain prompt control events and must bypass an optional wakeup-latency filter.

A second runnable thread arriving on a tickless busy CPU must cause either
immediate preemption or installation of a finite future policy deadline. Do not
suppress its IPI just because the new thread should not preempt immediately.
Initially send one coalesced reevaluation IPI; optimize suppression only with an
explicit published current/deadline state and a proof against lost updates.

Preserve enqueue-before-notify, pending-bit/recheck ordering, and the idle
monitor/recheck/STI-wait handshake. Any future remote-wakeup inbox needs its own
owning reference, single-membership rule and empty-to-nonempty notification
protocol; add it only if contention measurements justify it. Direct short
destination-queue locking is a reasonable initial implementation.

TSC-deadline and LAPIC one-shot fallback remain capability gated. Avoid hardware
timer writes if the programmed earliest event is unchanged. Keep reference-clock
maintenance when needed. Modern scalar bit operations help CpuSet scans;
MONITOR/MWAIT(X) supports idle waiting and qualified MWAITX supports user waits.
WAITPKG remains gated. None replaces queue synchronization, IPIs for control
events, fairness accounting, or topology discovery. No SIMD/TSX scheduler paths
are proposed.

## Ownership and scalability safeguards

Retain the existing wait -> thread -> queue lock order. Stealing/migration must
detach under source queue lock, release it, then validate under thread lock and
publish under destination lock. The detached candidate needs explicit exclusive
ownership until requeue/run/retirement; reference lifetime must cover the gap.
Do not acquire thread locks underneath runqueue locks. Prefer this protocol over
adding pairs of queue locks and changing all wait/wake ordering.

No active stack is migratable. Affinity changes are revalidated after detach;
timer-cleanup pins override migration until released. Preserve CET shadow-stack,
full xstate and KPTI switching. Balance accounting must handle detached and
pending-wakeup states without double counting or losing work. No scheduler lock
may span a switch, blocking allocation, checked user copy or synchronous RPC.

Align and separate hot owner-local fields from remotely updated queue/wakeup
fields. Allocate topology once at boot; preallocate intrusive queue metadata with
threads. Cache groups and any service hints have quotas, checked permissions and
independent lifetime. Locality is a performance preference, not a security
boundary; SMT sharing does not provide isolation between mutually distrustful
processes. Core scheduling/SMT isolation is a separate optional policy project.

## Implementation and validation sequence

Current implementation status: CPU-local EEVDF and bounded LLC assistance run
in the kernel; FIFO and assistance-off remain comparison switches. H2 is an
opt-in shared-domain adapter with compact integer allocation and explicit
asynchronous running-slot ownership. Topology-aware placement, optional measured
process LLC hints, occupied-member cross-domain balancing, weighted/sustained/
fan-in/cache/affinity workloads, pinned SMT tooling and audited 32-CPU/128-thread
admission are implemented. Group hints remain off by default; execution bursts
remain telemetry. These mechanisms do not implement hierarchical group fairness,
NUMA policy or SMT capacity weighting. See [the comparison report](scheduler-comparison.md)
for the qualification results and measured tradeoffs, and
[the model report](scheduler-model.md) for ownership and accounting contracts.

| Stage | Deliverable | Exit criteria |
| --- | --- | --- |
| S1 | Baseline telemetry, explicit enqueue reasons and queue/accounting invariants | Existing scheduler/IPC tests pass; per-CPU bounded traces distinguish wake, preempt, yield, migrate and timer causes |
| S2 | Validated topology, CpuSet audit and CPU-local/LLC-aware round robin | Synthetic sparse/SMT/multi-LLC cases; affinity/pin races; no regressions with topology disabled |
| S3 | Fair-policy reference model, intrusive queue and elapsed accounting | Differential host tests; weighted service, debt, fork, migration, overflow and request-renewal properties |
| S4 | Fair-policy integration with one-shot events and selective preemption | Tickless single-task case; second-arrival and eligibility events; wake/idle/IPI races; production boot |
| S5 | Hierarchical balancing and measured group LLC preference | Busy-queue progress; overload spill; no streaming regression hidden by averages; group exec/exit lifetime stress |
| S6 | Full SMP qualification and documentation | 1/4/16 and audited 32 CPUs; forced clock/idle/xstate paths; IPC/sync/CET/VM regressions and sustained load |

S3 must settle the precise sleep-debt policy and integer reference model before
S4. S5 can introduce balancing before enabling group aggregation, keeping separate
diagnostic switches for each. Optional remote inboxes and richer service-group
hints follow evidence, not the stage checklist. Parameter sweeps are useful to
detect fragile behavior, but picking universally optimal constants is not a gate.

## Measurement plan

Extend the existing IPC/sync runners with a scheduler runner and pure host policy
tests. Keep FIFO, topology-only and fair-policy configurations reproducible from
the same source. Retain raw samples, source/image hashes, actual guest topology,
host topology and VM/vCPU affinity. Run configurations sequentially and interleave
baseline/candidate repetitions to detect thermal/host drift.

| Workload | Main question |
| --- | --- |
| One CPU-bound thread, idle system, then delayed competitor | No gratuitous scheduler tick; prompt timer arming/preemption on arrival |
| Equal/weighted CPU-bound threads, pinned and floating | CPU-service fairness, runnable-to-run latency, no starvation |
| Short sleeper mixed with CPU hogs; deliberate yield/sleep abuse | Tail latency without manufacturing extra service credit |
| Pipe/channel/futex/ring ping-pong and fan-in | Existing IPC gains survive; same-core/LLC/cross-LLC migration costs |
| Shared-data worker group versus independent groups | LLC aggregation benefit, overload spill, fairness across groups |
| Private streaming buffers larger than cache | Avoid over-aggregation and memory-bandwidth collapse |
| Bursty and sustained oversubscription | Busy balancing, scan limits, IPI coalescing and queue lock contention |
| Fork/exec/exit, signals, affinity changes, timed-wait cancellation | Lifetime correctness under migration and concurrent teardown |

Use the patterns of LMbench context-switch/pipe tests, hackbench-style fan-in,
schbench-style wake latency and sysbench CPU/mutex loops as inspiration; implement
only their relevant algorithms with Tunix's available APIs. These are Tunix
benchmarks, not conformant runs or directly comparable scores of those suites.

Report throughput, p50/p95/p99/max wake-to-run and request latency, per-thread
service share/error, within/across-LLC migrations, involuntary switches, IPIs,
timer arms/interrupts, scan work and lock hold/contention. Include maximum runnable
wait and per-producer completion so starvation is not hidden by good medians.
Separate userspace spinning, scheduled wall time and charged execution.

Synthetic topology tests prove policy correctness only. Physical locality claims
need vCPUs pinned to known host cores/LLCs with verified host topology, or a
bare-metal boot. Guest CPUID cache geometry and a successful KVM run alone do not
establish LLC placement. Host scheduling and VM exits remain confounders; use
real PMU cache-miss data only where available and trustworthy, never fabricated
guest counters. No PCID/WAITPKG/AVX-512 coverage claim without actual execution.

Run host policy tests with sanitizers, production GPR audit, full userspace/IPC/
sync/lifecycle tests, platform/clock/reference/HLT/xstate/CET variants and a
SELF_TESTS=0 ring-3/keyboard boot. Retain the original FIFO comparison until the
new policy's correctness and overhead are established.

## Relationship to pending VM and IPC work

[Shared-memory invalidation](vm-shared-resize-plan.md) needs its own ownership
protocol regardless of scheduler quality. Pathname sockets/FIFOs require mutable
VFS lifetime; mq_notify requires notification registration/lifecycle; realtime
waits need wall-clock and clock-change semantics. Scheduler deadlines must stay
monotonic and are unrelated to adding CLOCK_REALTIME. Do not bundle these projects
into the scheduler implementation or claim the scheduler resolves them.
