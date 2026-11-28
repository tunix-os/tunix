# Scheduler direction and remaining work

CPU-local EEVDF with bounded LLC assistance (H1) is implemented and is the default.
FIFO remains available for experiments; shared-LLC EEVDF (H2) is integrated as an
opt-in, bounded comparison. The topology, accounting, integration and qualification
stages are complete within their documented scope. [Accounting models](scheduler-model.md)
define the precise policy; [comparison workflow](scheduler-comparison.md) defines
measurement and current follow-ups. Superseded alternatives and measured selection
rationale live in [historical notes](historical_notes.md#scheduler-selection-and-rejected-alternatives).

## Current policy

| Control | Default and meaning |
| --- | --- |
| `SCHED_POLICY` | `eevdf`; alternatives `fifo`, `eevdf-shared` |
| `SCHED_LLC_ASSIST` | `1`; bounded H1 busy pushes and idle pulls |
| `SCHED_PROTECT_NS` | `50000`; charged dispatch protection, not a latency guarantee |
| `SCHED_TOPOLOGY` | `1`; validated core/LLC placement |
| `SCHED_GROUP_LLC` | `0`; optional measured process LLC preference |

Ordinary threads use weight 1024 and fixed 5-ms requests. Fairness is per thread,
not a per-process CPU quota. Preemption, yield, sleep and migration must preserve
the model's request/debt rules. H1 normalizes lag at an empty destination; this
is a deliberate local-fairness boundary, not conserved global entitlement.
Execution accounting includes kernel/IRQ work and host vCPU descheduling. It is
elapsed dispatch time, not exact task-only CPU execution or host residency.

CPU-local scheduling sizes its masks from discovery. H2 retains a 64-CPU mask
and shares the other policies’ task admission budget. See [task scalability](task-scalability-plan.md)
for budgets, arithmetic bounds, retained charges and measured limits.

The CPU-local scheduler also supports a fixed-priority class for
`SCHED_FIFO` and `SCHED_RR`. Each CPU uses intrusive FIFO lists in 99 priority bands.
Higher-priority wakeups preempt a running task, with FIFO position and
unexpired RR service preserved across the handoff. A 5-ms RR quantum arms
the local timer when equal-priority work is ready. The current implementation
keeps realtime queues CPU-local and uses normal affinity handoff if a task's
CPU becomes ineligible. A policy change to a ready task updates its queue
membership under the thread and run queue locks. Explicit changes to a running
task apply after switching to its CPU's idle stack. The old class finishes
accounting first, and class changes retain the fair request and outstanding lag.

Each CPU gives the realtime class 95 ms of every 100 ms window when ordinary
work competes for the CPU. This uses Linux's default 95% share with a shorter
window for desktop responsiveness. Realtime tasks can use spare cycles, which
still count against the current window. A local deadline makes ordinary work
eligible when the budget is spent and restores realtime precedence when the
window renews. A lone realtime task can run ticklessly. Accounting uses elapsed
dispatch time, so interrupt delivery and nonpreemptible regions affect the
handoff latency. An explicit realtime grant requires machine-administration
authority. The pthread API targets the caller's own process and uses complete
thread identities.

The scheduler's priority source API composes the base priority with the highest
live source on a thread. Each synchronization object owns its intrusive source
and a lifetime lease on the target. A source can move a ready thread between
classes or request a handoff on its running CPU. A local runner with no competing
ready tasks can change its effective priority on the same stack under the run
queue lock. Withdrawing a source restores the
highest remaining contribution or the base policy. Base policy queries and
inheritance use the configured values. Priority-protect pthread mutexes attach
a source when taking ownership and withdraw it on release or owner retirement.

Priority-inherit mutexes index active owners and waiters by futex identity.
The graph lock serializes ownership publication, ordered handoff, and donation
along acyclic wait chains. A chain walk visits only affected owners. Each
mutex keeps waiters by effective priority and arrival order. Timeout,
interruption and unlock remove the corresponding contribution. The graph
lock is shared by priority-inherit mutexes. Ordinary and priority-protect
mutexes use their existing independent paths.

The Ryzen 9950X synchronization benchmark used two KVM vCPUs pinned to cores
1 and 2, full LTO, AUTO waits with qualified MWAITX, two warmups and nine
samples. The table shows median elapsed time per lock/unlock pair before and
after in-place priority changes. Two-thread rows show aggregate throughput.

| Mutex workload | Threads | Baseline ns/pair | In-place ns/pair |
| --- | ---: | ---: | ---: |
| Ordinary uncontended | 1 | 11 | 11 |
| Ceiling uncontended | 1 | 6,694 | 2,531 |
| Inheritance uncontended | 1 | 2,316 | 2,255 |
| Inheritance, separate locks on one page | 2 | 1,456 | 1,358 |
| Inheritance, separate pages | 2 | 1,373 | 1,384 |
| Inheritance, one shared lock | 2 | 5,806 | 5,777 |

Reproduce with `make -j32 benchmark-userspace USER_TEST_CPU_PM=1
SYNC_BENCH_VCPU_CPUS=1,2 SYNC_BENCH_HELPER_CPUS=0,8,16,24
SYNC_BENCH_REQUIRE_BACKEND=mwaitx` on the 9950X. The ceiling workload went
from two dispatches per pair to fewer than one per thousand pairs. The timings
include the remaining syscall and checked VM ownership work. The inheritance
cases still include the shared graph interlock and, for the shared-lock case,
wait placement and wakeup.

## Topology and placement

Discover topology using admitted CPUs' CPUID core/cache data, with dense CPU
indexes distinct from APIC IDs. Immutable masks describe cores and LLCs; invalid
or unknown topology falls back to singletons. LLC means the highest shared data/
unified cache, not a presumed L3/CCD. Guest geometry alone does not prove physical
placement; performance comparisons require verified host affinity.

Placement prefers idle physical cores before SMT siblings, honors affinity and
migration pins, and applies bounded LLC preference. H1 assistance inspects bounded
peers/candidates with source-owned demand deadlines; it has no shared LLC leader
or periodic all-queue scan. Initial placement still scans the bounded CPU array.
Optional process hints retain process ownership through exec/exit and reset on
exec; they do not change entitlement or estimate a working set from virtual size.

SMT and heterogeneous CPUs currently have equal logical capacity. TSC frequency
is not a capacity estimate. NUMA placement, memory migration, CPU hotplug and
cross-process cache groups remain separate work. Locality and SMT sharing are
not security isolation boundaries.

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
The runtime uses a bounded charged-service protection interval to limit wake storms, without
allowing indefinite starvation. Signals, termination and forced-affinity changes
remain prompt control events and must bypass an optional wakeup-latency filter.

A second runnable thread arriving on a tickless busy CPU must cause either
immediate preemption or installation of a finite future policy deadline. Do not
suppress its IPI just because the new thread should not preempt immediately.
Send one coalesced reevaluation IPI; optimize suppression only with an
explicit published current/deadline state and a proof against lost updates.

Preserve enqueue-before-notify, pending-bit/recheck ordering, and the idle
monitor/recheck/STI-wait handshake. Any future remote-wakeup inbox needs its own
owning reference, single-membership rule and empty-to-nonempty notification
protocol; add it only if contention measurements justify it. Direct short
destination-queue locking is a reasonable initial implementation.

TSC-deadline and LAPIC one-shot fallback remain capability gated. Avoid hardware
timer writes if the programmed earliest event is unchanged. Keep reference-clock
maintenance when needed. Modern scalar bit operations help CpuSet scans;
MONITOR/MWAIT(X) supports idle waiting; userspace MWAITX/WAITPKG follow the
qualified [wait policy](synchronization.md). None replaces queue synchronization, IPIs for control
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

## Future changes and acceptance gates

Further changes are evidence-driven: H2 churn/relocation and shared-lock cost, broader process
hints, capacity weighting and NUMA. Dynamic H2 scaling would need incremental
accounting and a new rational oracle; increasing arrays alone is insufficient.
The opt-in short-burst experiment and untimed wake placement are described in
[scheduler interactive measurements](scheduler-interactive.md). Scheduler handoff, donation, user weight APIs,
hierarchical group shares and realtime admission require separate designs.

For each policy change, first specify accounting and ownership transitions, then
extend the exact/production differential tests. Preserve failed-admission behavior,
service remainders, sleep debt, empty-destination semantics and off-stack leases.
Only then compare immutable images under verified placement. Keep FIFO and
assistance-off controls; vary one mechanism at a time where semantics permit.

## Measurement plan

Use the existing IPC/sync/scheduler runners and pure host policy tests. Keep FIFO, topology-only
and fair-policy configurations reproducible from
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
SELF_TESTS=0 ring-3/keyboard boot. Retain FIFO as a comparison policy.

## Relationship to VM and IPC work

[Shared-memory invalidation](shared-memory.md) implements its own ownership
protocol independently of scheduler policy. Pathname sockets require mutable
VFS integration; mq_notify requires notification registration/lifecycle; realtime
waits need deadline and clock-change semantics beyond the RTC-backed clock read.
Scheduler deadlines must stay monotonic. Do not bundle these projects
into the scheduler implementation or claim the scheduler resolves them.
