# Scheduler comparison: pinned baseline

Started 2026-10-16 following approval to compare H1 (per-CPU EEVDF with bounded
LLC peer assistance) and H2 (shared-LLC EEVDF). Pinned IPC baselines, guest
topology discovery, performance-only scheduler telemetry and controlled scheduler
workloads are now implemented. Exact-rational accounting models, the intrusive
fair queue index, bounded integer accounting and combined CPU-local policy core are available; see the
[model report](scheduler-model.md).
The default `SCHED_POLICY=eevdf` runtime now includes bounded LLC assistance;
`SCHED_LLC_ASSIST=0` preserves the local baseline. Richer topology/group placement
remain outstanding. H2 now has an opt-in shared-LLC kernel adapter and a
bounded integer allocator compared with the exact models. `SCHED_POLICY=fifo` remains available for experiments. Later sections
record each implementation step; historical results retain their original scope.

The [scheduler proposal](scheduler-plan.md) and [hybrid review](scheduler-muqss-review.md)
define the subsequent policy work. Keep MuQSS-inspired bounded selection-time
assistance and ULE-inspired topology/affinity reasoning in the comparison.
Execution-burst observations should initially be telemetry; enable request-length
adaptation as a separate experiment after fixed-request policies work.

## Host placement and measurement protocol

Linux sysfs confirms an AMD Ryzen 9 5950X with two 32-MiB LLC domains, each with
eight physical cores and sixteen hardware threads. `/dev/kvm` is accessible and
the measurements below executed under KVM using the custom QEMU build.

| Four-vCPU profile | Ordered host CPUs for vCPUs 0–3 | QEMU topology |
| --- | --- | --- |
| Same LLC | 1, 2, 3, 4 | One socket, one die, four cores, one thread/core |
| Split LLC | 1, 2, 9, 10 | One socket, two dies, two cores/die, one thread/core |

In both profiles, helper threads use CPUs 0, 8, 16 and 24: both hardware threads
of one reserved core in each LLC. The selected vCPUs use distinct physical cores.
Their unused SMT siblings are not used by QEMU, but remain available to other
host tasks. There is no host CPU isolation, governor change or frequency lock.

`tools/qemu_affinity.py` discovers allowed online CPUs and validates reciprocal
cache/sibling masks. It chooses one hardware thread per core and reserves helper
cores. The runner starts QEMU paused, identifies actual vCPU TIDs through QMP,
assigns singleton affinities and verifies all child threads before boot.
It records QMP topology properties as well as host topology. Synthetic guest
topology alone is not evidence of physical placement; the actual affinity is.
The newer scheduler suite also validates guest CPUID cache discovery against
the physical pin assignment; the original IPC baseline did not perform that check.

An initial run was rejected because `kvm-nx-lpage-re` appeared during boot with
affinity inherited from a vCPU. It is excluded from the results. The IPC benchmark
now emits a placement checkpoint and waits one second before any measured work.
At that checkpoint the runner pauses QEMU, rehomes late helpers, verifies all
threads again, and resumes. If measurement has already started, the run fails.
Final affinity verification is required for success. These are three snapshots,
not continuous tracing of transient host threads. Kernel performance diagnostics
printed earlier in boot precede this checkpoint and are excluded from this comparison.

The same image ran six times, alternating profile order across three repetitions:
same/split, split/same, same/split. Each run includes 41 latency workloads with
nine measured batches of 128 round trips, six streaming workloads and nine
four-producer fan-in samples. Native monitor waits are enabled with `cpu-pm=on`;
AUTO retains the existing qualified wait selection. Each boot selected validated
common TSC. No guest scheduler policy or wait-backend default changed.

## Initial observations

The following round-trip figures are medians across three run summaries; each
run summary is the median of its batch mean round-trip times. Parentheses show
the minimum and maximum of the three summaries, not confidence intervals.

| 64-byte thread workload | Same LLC, microseconds | Split LLC, microseconds |
| --- | --- | --- |
| Channel | 16.57 (15.71–16.69) | 16.63 (16.42–16.86) |
| Pipe | 16.37 (15.46–16.79) | 16.57 (16.23–16.77) |
| Ring, park | 15.73 (14.58–15.75) | 15.54 (15.27–16.21) |
| Ring, AUTO | 2.74 (2.51–3.31) | 2.71 (2.60–3.18) |

64-byte AUTO-ring streaming was 554.6 MiB/s within one LLC and 534.5 MiB/s
across the split profile (median run summaries). These measurements do not force
communicating guest threads onto different LLCs: the guest scheduler still
places them freely among its vCPUs. Thus this is a comparison of VM placement
profiles, not a direct measurement of inter-LLC cache-transfer cost.

Four-producer channel fan-in is a promising stress case. The median sample p99
within each run was 88.9, 67.2 and 97.9 microseconds for the same-LLC profile;
103.8, 332.4 and 316.9 microseconds for the split profile. These are medians of
sample quantiles, not pooled p99 estimates. They include queueing and scheduling,
not just runnable wait. Preserve them as a hypothesis to investigate with more
telemetry, not proof of a cache or scheduler cause.

AUTO-ring results can vary substantially: split-profile 4096-byte thread
round-trip run summaries ranged from 6.31 to 16.42 microseconds. Short samples,
host activity, guest placement and transitions between hardware waiting and
parking can all affect these measurements. No H1/H2 winner can be inferred.

Raw samples, serial logs, affinity snapshots, image hashes and source metadata
are under `build/scheduler-baseline-4-v2/`; its manifest is complete and all six
affinity reports are verified. The excluded first attempt is under
`build/scheduler-baseline-4/`, with an incomplete manifest. Generated data stays
outside Git. The measured image SHA-256 is
`30a0c1e76a9d847baded1bbcc845c7b665baa4e1fcce29f8e1eea7a4700c04ac`.

## Reproduction

Build the custom QEMU first if needed. From the repository root:

```sh
make test-qemu-affinity
make -j4 benchmark-scheduler-baseline \
  SCHED_COMPARE_CPUS=4 SCHED_COMPARE_REPEATS=3 \
  SCHED_COMPARE_OUTPUT=build/scheduler-baseline-new
```

The target builds the IPC performance image with `SELF_TESTS=0 SCHED_DEBUG=0
PERF_TESTS=1 IPC_BENCHMARK=1`, checks GPR-only production objects, then runs the
interleaved matrix sequentially. The output directory must not already exist;
choose a new name to preserve earlier samples. No other VM or heavy build should
run concurrently. `taskset` from util-linux is required for pinned runs.

For an already-built image:

```sh
PYTHONDONTWRITEBYTECODE=1 python3 tools/scheduler_compare.py \
  --disk build/ipc-benchmark/images/tunix.img \
  --output build/scheduler-baseline-another --cpus 4 --repeats 3
```

`--label` records a human label; it does not change or detect the scheduler in
the image. Image hashes must match before and after every run. Six-vCPU profiles
are also representable on this host; eight-vCPU single-LLC runs require a
different helper reservation strategy and are intentionally rejected by this
initial planner. SMT and full-machine profiles remain separate future work.

Validation so far: seven host topology/affinity tests, performance-image build
and GPR audit, six complete pinned KVM IPC runs, and an ordinary unpinned KVM
boot reaching the ring-3 hello marker. This does not establish correctness of
any new scheduler, since none is integrated yet.

## Next comparison milestones

1. Extend the implemented topology/telemetry/workloads with explicit enqueue
   reasons, bounded event traces, affinity-change races and delayed competitor
   admission. Current fixed-affinity tests already force specific placement;
   they do not cover every S1/S2 exit criterion.
2. Connect the host-validated CPU-local policy core to kernel Thread references,
   queue clocks and the off-stack handoff. Accounting/index membership, delayed
   sleepers and rebasing are joined in that core. H2's model includes simultaneous
   service, affinity/capacity constraints, matching and borrowing; its production
   allocator and event protection remain open. A shared single-CPU tree alone is
   not a multiprocessor fairness model.
3. Integrate H1 with fixed requests and bounded scalar peer hints, retaining
   tickless progress events. Compare assistance off/on before adding burst-based
   request adaptation. Preserve off-stack publication and existing lock order.
4. Integrate H2 after its model passes, using the same workload and request
   settings where semantics permit. Interleave candidate images as well as host
   profiles; verify the selected policy in guest output. Compare service fairness
   and contention alongside latency and useful throughput.
5. Extend to saturation, affinity-restricted work, mixed compute/IPC, asymmetric
   queues, sole-runner timer transitions, SMT and additional physical cores.
   Choose defaults only after these results; retain FIFO as a regression baseline.

## Controlled scheduler suite

`make benchmark-scheduler SCHED_COMPARE_OUTPUT=build/scheduler-controlled-new`
builds a separate `PERF_TESTS=1 SCHED_BENCHMARK=1` image, with scheduler debug
checks disabled for measurement. It runs the same interleaved host profiles as
the IPC baseline. `tools/scheduler_compare.py --suite scheduler` accepts an
already-built image. The runner requires guest policy `fifo`; a future candidate
must add explicit policy identification and validation rather than relabeling
FIFO output. Records retain warmup sample 0; summaries use samples 1–3.

Each VM runs these workloads:

| Workload | Affinity and purpose |
| --- | --- |
| `pinned` | Four compute workers on CPU 0, exposing preemption and runnable wait |
| `balanced` | Two compute workers per CPU, exposing equal-service behavior |
| `floating` | Twice as many workers as CPUs, all allowed everywhere; records migrations |
| `sleeper` | Three compute workers plus one worker sleeping 1 ms between bursts, on CPU 0 |
| `same-cpu` | Two alternating wait-queue workers on CPU 0 |
| `same-llc` | Alternating workers on distinct cores sharing CPU 0's LLC, when known |
| `cross-llc` | Alternating workers on CPU 0 and a CPU in another LLC, when known |

Compute workers do dependent scalar operations without cooperative yielding for
a shared 200-ms deadline. Their counters cover their full lifetime, including
the initial gate; scheduled service includes interrupts/VM descheduling and
instrumentation. It is not host residency, exact useful CPU execution, or EEVDF
service debt. A worker finishing its last bounded compute batch may overshoot
the common deadline. CPU counter deltas bracket release and joins with sequential
RPC snapshots; reclamation and serial printing happen afterward. This is not an
instantaneous system-wide snapshot.

Runnable wait begins before queue placement/publication and ends at dispatch
accounting before the context switch. It includes placement, lock acquisition
and dispatch setup, excludes blocked time and the on-stack handoff, and survives
affinity-revalidation requeues. Logarithmic histograms have 32 buckets plus exact
totals/maxima. Bucket 0 includes 0–1 ns; bucket b covers [2^b, 2^(b+1)) ns, with
the last bucket collecting larger waits. Clock regressions are counted and
reject benchmark completion. Histograms must sum to dispatch counts.

Bursts accumulate scheduled wall time across yield/preemption and end on a park
or exit, including a park immediately followed by a racing wake. These observations
do not alter priority or request length. Cross-LLC migration counts require known
topology. Queue lock acquisition/hold time includes measurement overhead;
contention means at least one failed atomic acquisition, not a speculative hint.
IPI counters distinguish local requests, sent/coalesced remote kicks and received
reschedule interrupts. Steal probes/successes and slice expiries are separate.
No new periodic timer or balancing scan was added.

Handoff samples measure publication-to-consumption elapsed time, including queue
wakeup and scheduling; they are not pure runnable-wait samples. Each direction
retains 127 raw samples after excluding its first rendezvous. The parser rejects
missing/duplicate workloads, missing directions, invalid topology masks and
counter/histogram inconsistencies. It then compares every guest sibling/LLC
relationship with the corresponding pinned physical host CPUs.

All detailed counters and timing reads compile only under `PERF_TESTS`; the
normal userspace telemetry ABI is unchanged. Compare instrumentation overhead
with uninstrumented builds before using these measurements to select defaults.
The controlled scheduler suite and the original IPC suite are different images
with different measurement overhead; their absolute times are not interchangeable.

## Guest topology contract

The bounded decoder in `cpu_topology.hpp` is shared with sanitizer-enabled host
tests. It prefers CPUID 1F, then 0B for SMT/package ID widths; AMD topology
extensions provide a fallback. AMD deterministic caches use 8000001D only when
TopologyExtensions is enumerated; Intel uses leaf 4. The highest data/unified
cache defines the LLC. Sharing counts are rounded up to an APIC-ID bit width;
APIC IDs are never used as dense array indexes. Cache size multiplication is
overflow checked. Malformed, unterminated or inconsistent descriptions become
unknown singleton groups, with core and cache validity tracked independently.
Duplicate CPU identities are fatal rather than allowing ambiguous routing.

The BSP constructs symmetric masks after AP admission and release-publishes one
immutable table. Before publication, readers receive unknown singleton groups.
There is no CPU hotplug support. Differing SMT widths conservatively disable
core grouping; this is not yet a hybrid-core capacity model or NUMA topology.
The decoder follows the architectural enumeration in the
[AMD system programming manual](https://docs.amd.com/api/khub/documents/sD1_QL~h4Afq2_tvzxqqSQ/content)
and [Intel CPUID specification](https://cdrdv2-public.intel.com/874239/252046-082-sdm-change-document.pdf).

QEMU deliberately excludes `topoext` from `-cpu host` auto-enablement
(`target/i386/cpu.c`, `no_autoenable_flags`); its KVM backend explicitly supports
synthesizing it (`target/i386/kvm/kvm.c`). The scheduler runner enables
`topoext=on,enforce=on` on AMD hosts with explicit guest topology. This describes
virtual topology and enables no new instruction. Neither a KVM patch nor forced
unsupported hardware instructions are involved. Without the extension the AMD
guest safely reports unknown LLCs; strict topology comparisons reject that run.
The current QEMU model reports 16-MiB guest LLCs while the host has 32-MiB LLCs.
Membership matches the physical placement; cache capacity is synthetic and must
not be used to claim native cache-size behavior.

## Controlled baseline results (2026-10-16)

Six interleaved four-vCPU runs completed under
`build/scheduler-controlled-4/`. All guest/host topology relationships, affinity
snapshots, image hashes and workload records passed validation. Each table entry
is the median of nine measured workload summaries (three samples per VM, three
VMs per placement profile); the raw samples remain available. These figures come
from the instrumented FIFO image, not either EEVDF candidate.

| Metric | Same-LLC VM | Split-LLC VM |
| --- | --- | --- |
| Balanced compute, maximum runnable wait per sample | 5.02 ms | 5.02 ms |
| Four workers on CPU 0, maximum runnable wait | 15.03 ms | 15.04 ms |
| Floating compute, maximum runnable wait | 25.03 ms | 20.03 ms |
| Floating compute, total migrations per sample | 8 | 7 |
| Floating compute, cross-LLC migrations | 0 | 5 |
| Same-core handoff p50 / p99 | 4.78 / 5.37 us | 5.55 / 7.29 us |
| Same-LLC distinct-core handoff p50 / p99 | 5.92 / 6.75 us | 6.87 / 11.88 us |
| Cross-LLC handoff p50 / p99 | Not available | 6.97 / 12.24 us |

Floating work has a useful runnable-wait/migration baseline for H1 assistance
and H2 shared dispatch to improve. These samples alone do not distinguish load
placement, host interference and cache effects. In particular, same-core latency
also changed between profiles: cross-LLC latency differences must not all be
attributed to cache coherence. Quantile entries summarize per-sample quantiles,
not one pooled distribution; no confidence interval or native-hardware claim
is implied. The benchmark observes bursts but does not yet adapt requests.

Validation of this implementation:

- `make -j4 test check-gpr disk`: all host tests, including the new topology and
  benchmark-parser tests; production C++ GPR audit and self-test image build.
- Four- and sixteen-CPU KVM self-test images reached `keytest: ready>` after the
  kernel and complete userspace tests, including synchronization, IPC, CET and
  lifecycle coverage. These runs used AMD topology enumeration explicitly.
- A `SELF_TESTS=0 SCHED_DEBUG=0 LOG_LEVEL=0 PERF_TESTS=0` build passed the GPR
  audit and reached the ring-3 hello and keyboard prompt. No detailed scheduler
  instrumentation is enabled in this configuration.
- Four-vCPU SMT topology produced sibling masks `0x3`/`0xc` and LLC mask `0xf`.
  Six-vCPU/two-socket topology with sparse APIC IDs mapped dense CPU 3 to APIC 4
  and LLC mask `0x38`. Required serial markers verified both.
- One- and sixteen-CPU controlled workloads passed with
  `FORCE_REFERENCE_CLOCK=1 MONITOR_IDLE=0 SCHED_DEBUG=1`; the parser validated
  all expected samples afterward. These unpinned runs establish fallback and
  accounting correctness, not comparative performance.
- All six interleaved pinned controlled runs passed the strict physical-placement
  check. Earlier default-host runs also exercised unknown-LLC singleton fallback.

Logs are retained as `build/scheduler-{regression-build,production-build,
production-smoke,userspace-4,userspace-16,smt,sparse,reference-1,reference-16}.log`.
The measured matrix remains under `build/scheduler-controlled-4/`. No new EEVDF
policy, weighted fairness guarantee, hybrid-core capacity model, NUMA balancing,
32-CPU support or burst-based adaptation is claimed by these tests.

## CPU-local EEVDF integration measurements

The first runtime adapter (`SCHED_POLICY=eevdf`, reported as `eevdf-local`) passed
full host regressions and 1/4/16-CPU KVM userspace boots, plus four-CPU production
and reference-clock/HLT boots. FIFO was still the default during this experiment and passed a four-CPU
regression boot. See the model report for lifetime and elapsed-time accounting.

Six instrumented CPU-local EEVDF runs used the same pinned profiles and three
alternating repetitions as the controlled FIFO baseline. All affinity/topology
checks passed. Raw output is in `build/scheduler-eevdf-local-4/`; the manifest is
complete. The image SHA-256 is
`59db1f8d746af55eedc85ffb26748c92f9def958521853ddca90bb35aed1b9d4`.

These are medians of nine measured sample summaries per layout. Handoff columns
are medians of per-sample p50s (microseconds), not pooled distributions:

| Workload | FIFO same LLC | EEVDF same LLC | FIFO split LLC | EEVDF split LLC |
| --- | ---: | ---: | ---: | ---: |
| Same-CPU handoff, us | 4.78 | 10.58 | 5.55 | 10.61 |
| Same-LLC handoff, us | 5.92 | 5.11 | 6.87 | 5.00 |
| Cross-LLC handoff, us | unavailable | unavailable | 6.97 | 7.53 |
| Balanced compute, million operations | 582.69 | 583.08 | 565.42 | 565.08 |
| Floating compute, million operations | 575.64 | 583.12 | 561.31 | 565.69 |

The FIFO data is from `build/scheduler-controlled-4/`, measured earlier, not
interleaved with these EEVDF images. Host frequency/activity are uncontrolled.
This comparison is exploratory; apparent improvements do not establish a win.

The same-CPU short-burst regression needs investigation before default selection.
For example, same-LLC run 0, sample 1 performed 351 task dispatches and 47 IRQ
preemptions under EEVDF, versus 258 dispatches and zero IRQ preemptions under FIFO.
The EEVDF sample p99 medians were 31.70/31.89 us for the two layouts. Inspect
eligibility events near dispatch, switch-time charging and premature preemption
of a thread about to park. Measure timer and policy costs separately before
changing request lengths or adding any preemption tolerance. Keep the exact
accounting model as the reference; any protection/granularity departure needs
explicit semantics and fairness tests.

Bounded LLC assistance and H2 remain outstanding. The next runtime work should
address this short-burst cost, then add bounded peer selection/topology placement
and rerun contemporaneous policy comparisons. These local results are not the
requested final H1 versus H2 comparison.

To reproduce the CPU-local matrix with policy verification:

```sh
make benchmark-scheduler BUILD_DIR=build/eevdf-comparison SCHED_POLICY=eevdf \
  SCHED_COMPARE_CPUS=4 SCHED_COMPARE_REPEATS=3 \
  SCHED_COMPARE_OUTPUT=build/scheduler-eevdf-new
```

## Protected EEVDF and timer programming comparison

The subsequent experiment isolated three variants built with the same timer
optimization: FIFO, strict CPU-local EEVDF, and CPU-local EEVDF with 50-us
non-renewing dispatch protection. Protection retains full service/debt accounting
and strict dispatch selection; see the model report for its bounded preemption
departure. The timer optimization avoids unchanged absolute-deadline writes and
sets the immutable APIC timer mode only once after calibration.

`tools/scheduler_variants.py` ran 18 VMs sequentially: three variants, two pinned
LLC layouts and three repetitions. Variant order rotated each repetition; layout
order alternated. All runs validated the actual host affinity, guest topology,
image hash, policy, protection interval and complete workload records. No other
test VMs or builds ran during this matrix. Host frequency and unrelated host
activity remain uncontrolled. Raw records and per-image/source hashes are in
`build/scheduler-protection-matrix/`, whose manifest is complete.

Values below are medians of nine measured sample summaries per cell. Handoff
values are microseconds, with per-sample p50/p99 medians reported separately;
they are not pooled quantiles or confidence intervals.

| Workload / layout | FIFO | Strict EEVDF | Protected EEVDF |
| --- | ---: | ---: | ---: |
| Same-CPU p50, same LLC layout | 3.35 | 8.71 | 4.19 |
| Same-CPU p99, same LLC layout | 4.01 | 26.15 | 4.52 |
| Same-CPU p50, split LLC layout | 3.99 | 24.17 | 4.20 |
| Same-CPU p99, split LLC layout | 5.28 | 27.47 | 5.88 |
| Same-LLC p50, same LLC layout | 4.93 | 4.38 | 4.37 |
| Same-LLC p50, split LLC layout | 6.12 | 4.95 | 4.45 |
| Cross-LLC p50, split LLC layout | 6.06 | 6.03 | 5.84 |
| Balanced compute, same LLC, million operations | 583.02 | 582.48 | 581.77 |
| Balanced compute, split LLC, million operations | 565.37 | 564.32 | 564.01 |

Protected EEVDF eliminated scheduler timer expirations in every measured
same-CPU handoff sample. It substantially reduced the strict policy's short-event
churn while retaining comparable compute throughput in this experiment. It still
costs more than FIFO on same-CPU handoffs; these results do not establish overall
superiority. Runnable-wait maxima, per-thread scheduled time and raw counters
remain available alongside the latency summaries. The 50-us interval is a useful
starting setting, not workload tuning or a real-time guarantee.

Accordingly, `SCHED_PROTECT_NS=50000` became the default for then-opt-in
`SCHED_POLICY=eevdf`; `SCHED_PROTECT_NS=0` retains strict behavior and exact-model
comparison. FIFO remained the OS default during this experiment. Bounded LLC assistance,
topology-aware placement and H2 remain outstanding. The next comparison must
retain this protected local baseline and identical timer behavior across policies.

Validation includes full host regressions/model comparisons; protected 1/4/16-CPU
KVM userspace runs; production boot; reference-clock/xAPIC/countdown/HLT fallback;
and the timer test covering repeated refresh past the hardware arm clamp.
`build/eevdf-protect-*` retains the implementation experiments, and
`build/scheduler-final-*` retains final default/FIFO regression checks.

Reproduce the matrix after building separate PERF_TESTS/SCHED_BENCHMARK images:

```sh
python3 tools/scheduler_variants.py \
  --variant fifo fifo 0 build/fifo-timer-perf/images/tunix.img \
  --variant strict eevdf-local 0 build/eevdf-trace/images/tunix.img \
  --variant protected eevdf-local 50000 build/eevdf-protect-perf/images/tunix.img \
  --cpus 4 --repeats 3 --output build/scheduler-protection-new
```

For each image, build with `SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1
SCHED_BENCHMARK=1`, the corresponding `BUILD_DIR`, `SCHED_POLICY=fifo` or `eevdf`,
and explicit `SCHED_PROTECT_NS=0` or `50000`. The single-image
`make benchmark-scheduler` target forwards and verifies its protection setting.


## Development default: CPU-local EEVDF

Following user direction, `SCHED_POLICY=eevdf` is now the build/development default,
retaining 50-us dispatch protection. This makes ongoing development exercise the
fair scheduler rather than reserving it for opt-in runs. It is a development
policy decision, not a claim that these small benchmarks establish universal
performance superiority. Tuning and more advanced workloads remain future work.
`SCHED_POLICY=fifo` remains supported for benchmark/design experiments; the
explicit `benchmark-scheduler-baseline` target continues to build FIFO.

HPET is active in the QEMU VM as the calibration/reference counter (100 MHz in
the validated logs). Normal boots select the qualified common TSC for clock
reads and local APIC TSC-deadline interrupts. Forced-reference/xAPIC/HLT testing
also passed using HPET directly for time and LAPIC countdown for interrupts.
HPET comparator interrupts are not used; its main counter and the CPU-local
interrupt timers have separate roles.

The default build (without a `SCHED_POLICY` override) passed the GPR audit and a
four-CPU KVM boot through the full userspace suite and `keytest: ready>`, requiring
both `policy=eevdf-local protect-ns=50000` and `clock: reference=HPET` markers.
Logs: `build/scheduler-default-{build,smoke}.log`.

## H1 bounded LLC assistance

`SCHED_LLC_ASSIST=1` adds assistance to default EEVDF and reports policy
`eevdf-llc`. Setting it to zero retains `eevdf-local`; FIFO remains separately
available. Both EEVDF variants retain identical 5-ms requests, 50-us dispatch
protection, accounting and timer-programming behavior.

A busy source inspects at most four queued nodes to find one mobile candidate,
then reads load hints from at most two rotating peers in its LLC and one outside
peer. Candidate-owned peer cursors avoid aliasing a fixed ready-list rotation
with a fixed peer rotation, which could otherwise miss restricted affinities
indefinitely. Prefer the lowest observed load, with an LLC peer winning equal
loads. Require source load to exceed destination load by at least two before
moving one thread. After migration, suppress another assistance move for 5 ms.
Unknown topology uses singleton groups and outside-peer rotation.

An idle CPU similarly probes at most three peers and at most four queued nodes
in total. Each selected donor gets a reserved scan budget, so a long local queue
cannot consume the outside-domain donor's budget. Queue-owned cursors are updated
on every unlink. Both paths detach under the source queue lock, release it, then
validate affinity/pins under Thread ownership before destination publication.
A retained policy lease covers that gap; active stacks are never candidates.
Existing local lag import and unfinished-request rules apply, including the
explicit empty-destination normalization described in the accounting model.

While movable queued work competes with another thread, a source-owned 5-ms
one-shot balance deadline guarantees an opportunity for busy assistance. It
forces an off-stack handoff when due; hard IRQ code never scans donor queues.
The next attempt is demand-driven. Sole runners and idle CPUs acquire no periodic
balance tick. This first implementation uses independent source-owned deadlines
instead of an elected LLC leader, avoiding a shared leader/hot counter. Persistent
immovable imbalance can still cause repeated attempts while the demand hints
remain true; tuning/backoff is future work.

The bounds apply to each assistance pass. They do not remove the existing
CPU-array scan for initial least-load placement or affinity-change notification.
Hints may become stale; they are not reservations or a global load invariant.
The initial implementation has no SMT-capacity ranking, process-group cache
aggregation, burst-adaptive request sizes, NUMA placement or global fairness
proof. It advances S5 but does not complete all S5/S6 criteria or H2 integration.

The controlled suite adds `imbalanced`: one pinned compute worker per CPU plus
one additional mobile worker per CPU, initially published on CPU 0 and then
allowed everywhere. All run to a common 200-ms deadline. This exposes service
imbalance even when every CPU is already busy. Compare per-thread scheduled
service as well as aggregate operations: good aggregate throughput can hide
workers receiving very different shares. Existing workloads and raw samples
remain unchanged. Assistance counters record attempts, peer/thread inspections,
pushes, known cross-LLC pushes and balance deadline expirations; parser checks
reject missing counters or violations of aggregate inspection bounds.

The busy-queue boot regression starts a pinned non-yielding runner on every
other CPU before creating extra CPU-0 work. It requires work to escape CPU 0
while those destination runners are still busy. It repeats with mobile threads
restricted to CPU 0 and the last CPU. Host tests cover sparse/64-bit peer masks,
bounded rotations and candidate-specific destination coverage.

### Assistance comparison results (2026-10-16)

`build/scheduler-assistance-final/` contains twelve verified sequential KVM runs:
assistance off/on, same-LLC/split-LLC placements, three rotating repetitions.
The manifest is complete. Both images use identical sources, benchmark cases,
request lengths, dispatch protection and timer behavior, differing in
`SCHED_LLC_ASSIST`. No other builds or test VMs ran during measurement. Host
frequency and unrelated activity remain uncontrolled. Values below are medians
of nine measured sample summaries per cell; latency values summarize per-sample
quantiles, not a pooled distribution or confidence interval.

| Metric | Local, same LLC | Assistance, same LLC | Local, split LLC | Assistance, split LLC |
| --- | ---: | ---: | ---: | ---: |
| Imbalanced: least-served thread, scheduled ms | 39.74 | 89.98 | 39.73 | 89.98 |
| Imbalanced: most-served thread, scheduled ms | 200.00 | 114.82 | 200.00 | 114.81 |
| Imbalanced: maximum runnable wait, ms | 20.05 | 20.06 | 20.05 | 20.06 |
| Imbalanced: total million operations | 583.96 | 583.13 | 566.27 | 564.99 |
| Balanced: total million operations | 583.15 | 583.01 | 565.09 | 565.22 |
| Floating: total million operations | 583.42 | 577.79 | 565.83 | 560.01 |
| Same-CPU handoff p50, us | 4.21 | 4.23 | 4.20 | 4.22 |
| Same-CPU handoff p99, us | 4.86 | 4.82 | 4.79 | 4.77 |
| Same-LLC handoff p50, us | 4.42 | 4.68 | 4.37 | 4.67 |
| Cross-LLC handoff p50, us | unavailable | unavailable | 5.87 | 5.71 |

Busy assistance made three pushes per measured imbalanced sample, substantially
improving service distribution while every CPU was already busy. It did not
improve the initial maximum runnable wait: a worker can still wait behind the
initial CPU-0 population before balancing settles. Scheduled time includes
interrupts and host descheduling; it is not native CPU residency.

There are costs: floating throughput decreased about 1%, and median floating
scheduler timer expirations rose from 43/82 to 334/317 for same/split layouts.
The new balance deadlines accounted for median 114/113 expirations. Queue hold
time also increased, while same-CPU handoffs and pinned balanced compute stayed
close. Same-LLC handoff p50 increased roughly 0.3 us, without a uniform p99
change. These results support busy-queue progress and expose follow-up overhead;
they do not establish an across-the-board performance win. Demand backoff and
coalescing balance deadlines with an already-near fairness event are reasonable
next experiments, provided continuously busy queues retain a finite progress
bound. No parameter sweep or request adaptation was performed.

Reproduction:

```sh
make -j4 disk check-gpr BUILD_DIR=build/assist-off SELF_TESTS=0 SCHED_DEBUG=0 \
  PERF_TESTS=1 SCHED_BENCHMARK=1 SCHED_LLC_ASSIST=0
make -j4 disk check-gpr BUILD_DIR=build/assist-on SELF_TESTS=0 SCHED_DEBUG=0 \
  PERF_TESTS=1 SCHED_BENCHMARK=1 SCHED_LLC_ASSIST=1
python3 tools/scheduler_variants.py \
  --variant local eevdf-local 50000 build/assist-off/images/tunix.img \
  --variant assistance eevdf-llc 50000 build/assist-on/images/tunix.img \
  --cpus 4 --repeats 3 --output build/assist-comparison-new
```

The earlier `build/scheduler-assistance-matrix/` was intentionally stopped to
repair peer/candidate rotation aliasing. It is incomplete and superseded by the
final matrix above; do not combine its samples with the final results.

Final validation passed: full host regressions and production GPR audit;
1/4/16-CPU KVM boots through the complete userspace suite and keyboard prompt;
unrestricted/restricted busy assistance at 4/16 CPUs; a
`SELF_TESTS=0 SCHED_DEBUG=0 LOG_LEVEL=0` production boot; forced HPET reference
clock/xAPIC/countdown/HLT kernel/userspace boot; and the retained FIFO four-CPU
regression. Logs are `build/eevdf-llc-{regression,smoke-1,smoke-4,smoke-16,
production,reference,final-host}.log` and `build/eevdf-assist-fifo.log`, with build
logs alongside them. These results do not establish 32-CPU, SMT-performance,
weighted runtime or bare-metal coverage.

## H2 kernel integration and comparison (2026-10-16)

H2 is now available with `SCHED_POLICY=eevdf-shared`; H1 (`eevdf`, with bounded
LLC assistance) remains the default. H2 owns one accounting/selection domain per
known LLC, reserves each running CPU slot until its owner switches off-stack,
and uses bounded push/pull assistance between domains. Unknown topology uses
singleton domains. The integer affinity allocator, asynchronous ownership and
timer contracts are described in [scheduler-model.md](scheduler-model.md).

`build/scheduler-h1-h2/` contains twelve verified sequential KVM runs with a
complete manifest: H1/H2, same/split LLC, three rotating repetitions. The 5950X
vCPUs were pinned to host CPUs `1,2,3,4` or `1,2,9,10`; helper threads used
`0,8,16,24`. Guest cache masks and host placement were checked before and after
measurement. No other builds or test VMs ran during this matrix. Frequency and
unrelated host activity were not controlled. Both policies used 5-ms requests
and 50-us dispatch protection; H2 additionally has its documented fixed 50-us
eligibility-event floor. These are initial implementations, not tuned policies.

Values are medians of nine measured sample summaries per cell. Per-sample
latency quantiles are summarized rather than pooled; these are not confidence
intervals. Service is scheduled guest wall time, including IRQs and host
descheduling, not physical CPU residency.

| Metric | H1, same LLC | H2, same LLC | H1, split LLC | H2, split LLC |
| --- | ---: | ---: | ---: | ---: |
| Imbalanced: least-served thread, scheduled ms | 89.98 | 94.52 | 89.98 | 84.28 |
| Imbalanced: most-served thread, scheduled ms | 114.82 | 99.30 | 114.81 | 139.90 |
| Imbalanced: maximum runnable wait, ms | 20.06 | 5.18 | 20.06 | 10.27 |
| Floating: maximum runnable wait, ms | 19.85 | 5.18 | 17.33 | 5.09 |
| Imbalanced: total million operations | 582.80 | 550.36 | 564.59 | 542.85 |
| Balanced: total million operations | 582.70 | 557.25 | 564.56 | 548.30 |
| Floating: total million operations | 576.13 | 547.86 | 560.47 | 540.20 |
| Pinned: total million operations | 146.60 | 127.00 | 145.36 | 122.52 |
| Sleeper: total million operations | 145.82 | 107.58 | 144.68 | 102.45 |
| Sleeper: maximum runnable wait, ms | 7.79 | 1.15 | 7.80 | 1.26 |
| Same-CPU handoff p50, us | 4.25 | 4.58 | 4.31 | 5.44 |
| Same-CPU handoff p99, us | 4.77 | 5.10 | 5.07 | 6.20 |
| Same-LLC handoff p50, us | 4.68 | 5.34 | 4.71 | 5.48 |
| Cross-LLC handoff p50, us | unavailable | unavailable | 5.81 | 6.24 |

H2 improves floating/imbalanced runnable waits and same-LLC service distribution.
It costs roughly 3–6% compute throughput in balanced/floating/imbalanced cases,
13–16% in pinned contention, and 26–29% in the sleeper mix. Handoffs also cost
more. Split-LLC imbalanced service distribution is worse despite shorter maximum
runnable waits: local domain fairness does not establish global fairness, and
the bounded cross-domain balancer takes time to redistribute initially clustered
work. Its four-slot cursor includes empty/sleeping slots, which can delay finding
a movable thread. Do not interpret the shorter wait alone as a fairness win.

Counters expose substantial short-event and shared-policy work. Same-LLC
balanced samples have median 166/2402 scheduler timer expirations for H1/H2,
344/4822 policy checks and 3/1007 sent reschedule IPIs. H2's corresponding rate
rebuild/flow counts are only 18/0. Same-LLC floating H2 has 27 rebuilds and 24
flow computations, but 2981 timer expirations and 6260 policy checks. Same-LLC
balanced cumulative queue/domain hold time rises from 0.093 to 4.130 ms. These
counters support focusing first on event/coalescing and selection/notification
costs, not assuming the rate solver dominates. Shared-lock hold telemetry includes
host preemption: `shared_lifetime_hold_max_ns` is a lifetime maximum since boot,
not a per-workload maximum or a hardware IRQ-latency bound.

Recommended follow-ups are to coalesce eligibility/protection events with useful
selection changes, avoid notifications unrelated to affected CPU assignments,
and use an occupied movable-member index for bounded cross-domain assistance.
Each needs the existing ownership/fairness tests plus a fresh isolated matrix;
none was silently applied during this comparison. H2's roughly 855-KiB static
domain workspace and bounded insertion-sort/matching costs also need reduction
before increasing admission limits. Retain H2 as an experimental alternative
while improving these costs; the current evidence supports retaining H1 as the
default EEVDF implementation.

Reproduction:

```sh
make -j4 disk check-gpr BUILD_DIR=build/h1-h2-perf SCHED_POLICY=eevdf \
  SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 SCHED_BENCHMARK=1
make -j4 disk check-gpr BUILD_DIR=build/h2-perf SCHED_POLICY=eevdf-shared \
  SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 SCHED_BENCHMARK=1
python3 tools/scheduler_variants.py \
  --variant h1 eevdf-llc 50000 build/h1-h2-perf/images/tunix.img \
  --variant h2 eevdf-shared 50000 build/h2-perf/images/tunix.img \
  --cpus 4 --repeats 3 --output build/scheduler-h1-h2-new
```

Validation passed full host regressions and the production GPR audit, including
1,353 production-rate/exact-oracle comparisons, weighted-service checks and
30,000 asynchronous policy interleavings. KVM coverage includes singleton boot,
four-CPU unknown/shared LLCs, sixteen CPUs in two LLCs, six CPUs with sparse APIC
IDs, four-CPU SMT topology with forced XSAVEC, reference-clock/xAPIC/countdown/HLT,
and a production ring-3/keyboard boot. Full test boots include userspace, IPC,
synchronization, signals, lifecycle and CET tests. H1 and FIFO regressions passed;
both H1 and H2 completed sixteen-CPU/4-GiB boots after the test correction below.
This is functional SMT coverage, not a pinned SMT-performance comparison.

The sixteen-CPU/4-GiB repeat exposed a pre-existing memory-scaling test assumption
under both H1 and H2. New CET shadow backing can permanently split a previously
untouched direct-map huge page. The test expected every frame consumed since its
baseline to return, incorrectly counting the new permanent table as a leak.
SELF_TESTS now counts actual published split-table pages; the assertion requires
exact reclamation of everything else and empty frame caches. Both corrected
boots recorded one new permanent table. No allocator lifetime or production
mapping behavior changed. The earlier failing logs are retained as diagnostics,
not successful validation.

Principal logs are `build/h2-final-checks.log`, `build/h2-final-16.log`,
`build/h2-final-sparse.log`, `build/h2-final-xsavec.log`,
`build/h2-reference.log`, `build/h2-production.log`,
`build/h1-final-16-fixed.log`, and `build/h2-fifo.log`. Earlier one/four-CPU
coverage is in `build/h2-smoke-1.log`, `build/h2-smoke-4b.log` and
`build/h2-shared-4.log`. Generated logs/images remain outside Git.

For an explicit shared-domain regression:

```sh
make -j4 test-shared-scheduler disk check-gpr \
  BUILD_DIR=build/h2 SCHED_POLICY=eevdf-shared
python3 tools/smoke.py --disk build/h2/images/tunix.img \
  --cpus 16 --memory 4096M \
  --topology '16,sockets=1,dies=2,cores=8,threads=1' \
  --cpu host,migratable=off,enforce=on,topoext=on --cpu-pm --timeout 90 \
  --require 'LLC=0xff00' \
  --require 'bounded busy-queue assistance passed CPUs=16 restricted=1' \
  --expect 'keytest: ready>'
```

## Five-stage scheduler follow-up (2026-10-16)

The follow-up implements useful-event H2 timers and affected-assignment IPIs,
bounded balance-event coalescing, an occupied movable-member index for H2
cross-domain assistance, topology-aware placement, opt-in measured process LLC
hints, compact H2 scratch and heap sorting, and expanded qualification workloads.
H1 remains the default EEVDF policy; FIFO and H2 remain comparison options.

The event experiment (`build/sched-events-comparison`) ran eight sequential pinned
four-vCPU KVM runs: two rotating repetitions, same/split LLC, original/event H2.
Each cell summarizes six measured samples. Same-LLC balanced throughput rose
from 558.04 to 579.37 million operations, and pinned contention from 127.17 to
143.01 million. One balanced sample reduced timer expirations from 2,428 to 450
and sent IPIs from 1,062 to 573. This has a tradeoff: median maximum runnable wait
for floating work increased from 5.28 to 16.55 ms, and imbalanced work from 5.27
to 19.02 ms. Fewer short reevaluations are not an unconditional latency win.

The next eight-run experiment (`build/sched-balanced-comparison`) compared event
H2 with the movable bitmap and balance coalescing. Split-LLC imbalanced workloads'
median least/most-served thread times improved from 87.82/127.50 to 93.85/109.21 ms.
Floating maximum runnable wait improved from 22.54 to 17.52 ms; throughput rose
from 547.61 to 557.76 million operations. Same-LLC throughput was essentially
unchanged. These are bounded local balancing observations, not a global weighted
fairness guarantee. The mobile index visits at most four real movable members
per pass instead of spending its budget on empty or sleeping slots.

The eight-run H1 group-hint experiment (`build/sched-group-comparison`, 512 MiB)
uses the extended workload suite and identical topology-aware placement in both
variants. Median shared-data operations were 28.65/28.53 million with hints
off/on in one LLC and 39.92/62.47 million across LLCs. The initial private random-access case (then labeled `streaming`) was 24.00/23.80
million in one LLC and 31.08/31.42 million across LLCs. This synthetic shared-data
benefit is encouraging, but not broad enough to enable group hints by default.
`SCHED_GROUP_LLC=0` avoids their dispatch-time observation cost; set it to 1 to
continue the experiment. The warmup establishes two real process groups, then
measures their shared buffers; it does not directly seed scheduler preference.

All these matrices use the 5950X with pinned vCPUs and separate helper cores,
rotating variant order, verified guest LLC masks, preserved image hashes and
raw samples. Frequency and unrelated host activity are uncontrolled. Service
means guest scheduled wall time, not host residency; quantiles are summarized
per sample, not pooled. The first three matrices predate expanded admission and
compact scratch; their image hashes identify the actual tested implementations.

H2 now keeps 62 KiB of static domain structures at 32-CPU capacity (native debug
build symbol size, including accepted dispatch commitments), plus 38.8125 KiB of scratch for each actual multi-CPU LLC, rather
than approximately 855 KiB at the previous 16-CPU capacity. Per-CPU queued-lock nodes add 2 KiB. Two LLCs therefore
need about 142 KiB before allocator overhead. Singleton domains allocate no scratch.
The selector uses in-place heap sorting; affinity matching still has bounded
augmenting-path costs and the domain lock remains a scaling limit to measure.

Admission is now 32 CPUs and 128 total threads, with 32 process groups unchanged.
CPU membership/shootdown masks retain explicit 32-bit checks. VM allocation
arenas stay at 16 independently of CPU count. Ordinary kernel thread stacks are
64 KiB; CET shadow stacks remain 32 KiB. The larger thread pool admits permanent
per-CPU workers alongside the expanded tests; it is not a promise of 128
simultaneous user threads in addition to kernel workers.

`SCHED_EXTENDED=1` adds one-second weighted and sustained compute, shared-data,
streaming, affinity-churn and many-producer fan-in workloads. Weighted service
uses 1:2:4:8 weights on one CPU; weights remain an internal test interface.
Shared-data uses dependent random reads; the final streaming case sequentially
reads private buffers with a running checksum. Neither is a conformant STREAM
implementation or an application performance forecast. Final images publish
`streaming_seq=1`; earlier images used private random reads under that label.
`tools/scheduler_variants.py --smt --cpus 8` pins two hardware threads per core
and verifies both host placement and guest topology. Thirty-two-vCPU boots are
functional coverage: reserving separate helper cores on this 32-thread host
precludes an equivalent fully pinned 32-vCPU performance claim.

`make test-scheduler-smp SCHED_POLICY=eevdf-shared` runs the sequential functional
matrix in a new output directory: 1/4/16/32 CPUs, sparse APIC IDs, group hints,
reference clock/xAPIC/countdown/HLT, XSAVEC with SMT, and production ring 3.
Use `SCHED_QUALIFICATION_OUTPUT` to preserve each run. The initial matrix exposed
and corrected placement of prepared AP threads before online publication;
affinity admission already permits those targets during startup. The 32-CPU run also exposed a test-address collision between CPU 31's private
mapping and the shared mapping probe, plus a stale userspace 16-CPU query bound.
The mapping probes now use separate leaves; the query test admits 32 CPUs.
Neither fix weakens production VM retirement. Failed logs remain in
`build/scheduler-final-h2`, `-v2` and `-v3` and are not counted as coverage.


### Qualification hardening (2026-10-17)

Repeated 32-CPU testing exposed intermittent five-second migration-test timeouts
with the shared-domain test-and-test-and-set lock. Captured state showed claimable
ready work and no retained active-stack or preemption exclusion on the BSP.
Adding an extra reference-clock read changed the outcome, so a passing diagnostic
run was not accepted as a fix. H2 now uses a queued lock with preallocated per-CPU
nodes: each waiter spins locally and existing waiters cannot be overtaken by
reacquisition. No global kernel lock replacement or context-switch protocol changed.

With the original five-second deadline and original clock-read frequency restored,
50 consecutive 32-CPU migration runs passed (`build/scheduler-queued-stress-*`),
including five reference-clock selections. Maximum measured migration-test time
was 2.521 seconds. The host lock test checks ordered handoff, mutual exclusion,
node reuse and balanced preemption pinning. These checks do not bound host
vCPU descheduling or prove a universal scheduler lag bound.

A separate reference-clock run exposed a test that could miss an entire 30-ms
park interval before observing it. Such completed attempts are now reaped and
retried with a fixed retry bound; they never count as affinity/park coverage.
The required twelve observed park/migration cases and their result checks remain.
Failure diagnostics distinguish worker admission, rendezvous timeout, register
state, reclamation and preemption coverage. Scheduler dumps copy state under the
domain lock and print after releasing it; all diagnostics compile out of production.

The compact allocator's traversal vectors now live with its flow scratch instead
of consuming nearly 7 KiB on boot/idle stacks. Its flow-routine stack frame fell
from 6,856 to 72 bytes in the native build. All 1,357 exact allocator comparisons
still pass. Workspace lifetime remains permanent after topology publication.

A separate native-host allocator comparison used the same 64-task/16-CPU
mixed-affinity case from commit `2e1f997` and the compact implementation, compiled
with `g++ -O2`, pinned to host CPU 1, and run in alternating order without VMs.
After one warmup pair, the median of five 100-solve means fell from 23.488 to
18.911 us (`build/scheduler-rate-cost/results.json`). This is a host microbenchmark,
not an IRQ latency bound or a guaranteed speedup for every affinity pattern.

Reproduce extended comparisons with fresh build/output directories:

```sh
make -j4 disk check-gpr BUILD_DIR=build/sched-h1 SCHED_POLICY=eevdf \
  SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 SCHED_BENCHMARK=1 SCHED_EXTENDED=1
make -j4 disk check-gpr BUILD_DIR=build/sched-h2 SCHED_POLICY=eevdf-shared \
  SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 SCHED_BENCHMARK=1 SCHED_EXTENDED=1
python3 tools/scheduler_variants.py \
  --variant h1 eevdf-llc 50000 build/sched-h1/images/tunix.img \
  --variant h2 eevdf-shared 50000 build/sched-h2/images/tunix.img \
  --cpus 8 --smt --memory 512M --repeats 2 --output build/sched-smt-new
make benchmark-scheduler SCHED_EXTENDED=1 SCHED_COMPARE_CPUS=8 \
  SCHED_COMPARE_SMT=1 SCHED_COMPARE_OUTPUT=build/sched-single-policy-new
```

The root extended benchmark target selects 512 MiB automatically; override with
`SCHED_COMPARE_MEMORY`. Direct variant-runner calls must specify adequate RAM.
Use `SCHED_GROUP_LLC=1` in a separate H1 build to compare process hints. Keep all
VMs/builds sequential during performance runs and retain the negative results.

### Asynchronous dispatch qualification

The first final eight-vCPU SMT comparison failed in
`build/scheduler-release-compare-8/1-split_llc-h2`: one affinity-churn worker did
no useful work within the common 200-ms interval. The run remains a failure;
the progress assertion was not relaxed. The earlier four-vCPU matrix completed,
but neither that result nor the queued-lock stress established churn progress.

H2 now preserves a ready-task destination once its owner observes and accepts a
preemption handoff. Replanning previously could redirect that destination before
the owner stopped. The commitment survives until dispatch, removal or incompatible
affinity; it never releases an active stack remotely. Merely proposed assignments
remain replannable. A host regression adds a more urgent arrival and repeated
affinity changes between acceptance and dispatch, then checks cancellation and
reuse. Weighted-service, exclusive ownership and asynchronous interleaving tests
continue to pass. Benchmark failures now print the failing worker and source line.

The first corrected split-LLC SMT run (`build/scheduler-dispatch-check-8`) passed
all 42 measured workload samples. Affinity-churn totals were 171–172 million
operations, but maximum runnable waits still approached 193 ms. This is a
remaining policy weakness, not a low-latency result or a universal progress bound.
Repeated comparisons and functional qualification are recorded below.

### Final pinned SMT comparison

`build/scheduler-dispatch-compare-8` completed eight sequential runs: two
repetitions of H1/H2 in same/split LLC layouts, eight vCPUs with two hardware
threads per core, 512 MiB guest RAM. Every workload/progress check and both
host/guest topology checks passed. Each table cell is the median of six measured
samples; runnable wait is the median of each sample's maximum, not a bound.
Operations are totals over the workload interval, not operations per second.

| Metric | H1 same LLC | H2 same LLC | H1 split LLC | H2 split LLC |
| --- | ---: | ---: | ---: | ---: |
| Balanced compute, million operations / 200 ms | 981.40 | 936.01 | 957.07 | 950.90 |
| Floating maximum runnable wait, ms | 46.88 | 12.23 | 50.41 | 10.64 |
| Sustained compute, million operations / 1 s | 4830.84 | 4838.66 | 4717.64 | 4704.88 |
| Sustained maximum runnable wait, ms | 52.28 | 12.26 | 51.47 | 15.04 |
| Sustained migrations | 19 | 1244 | 17 | 1281.5 |
| Fan-in per-sample p99, us | 26.87 | 36.93 | 30.51 | 48.65 |
| Affinity churn, million operations / 200 ms | 416.99 | 115.18 | 370.09 | 170.58 |
| Affinity churn maximum runnable wait, ms | 2.10 | 163.31 | 2.16 | 192.47 |
| Shared data, million operations / 400 ms | 56.38 | 54.23 | 62.13 | 63.12 |
| Sequential streaming, million reads / 400 ms | 2085.35 | 2222.98 | 3020.51 | 2816.07 |

H2 distributes sustained service more evenly: median least/most-served thread
wall times were 493.13/498.73 ms in one LLC, versus H1's 466.32/542.22 ms;
split-LLC values were 491.36/498.76 versus 467.31/545.43 ms. Both variants retained
approximately 1:2:4:8 weighted service. H2 achieves this with substantially more
migration and shared-domain work. For same-LLC sustained work, median aggregate
domain-lock hold time was 32.86 ms versus H1's 2.54 ms of per-CPU queue hold time;
these sums are not a single critical-section latency or a host CPU-time measure.

H1 remains the default. H2 is a useful fairness/design experiment, but the churn,
fan-in and migration costs do not justify making it the default. Further H2 work
should target affinity-change allocation cost and unnecessary dispatch relocation,
with explicit accounting/ownership regressions; simply shortening requests or
resetting migration debt would obscure the mechanism and change fairness.

The corresponding final four-vCPU matrix
(`build/scheduler-dispatch-compare-4`, eight runs, one hardware thread per core)
also passed all checks. It shows why the SMT gains should not be generalized:

| Metric | H1 same LLC | H2 same LLC | H1 split LLC | H2 split LLC |
| --- | ---: | ---: | ---: | ---: |
| Balanced compute, million operations / 200 ms | 577.85 | 569.91 | 561.15 | 560.02 |
| Sustained compute, million operations / 1 s | 2861.44 | 2859.72 | 2787.36 | 2779.46 |
| Sustained maximum runnable wait, ms | 22.67 | 16.06 | 17.82 | 20.03 |
| Fan-in per-sample p99, us | 9.25 | 12.92 | 11.83 | 14.85 |
| Affinity churn, million operations / 200 ms | 253.65 | 174.10 | 223.75 | 173.92 |
| Sequential streaming, million reads / 400 ms | 2606.36 | 2601.27 | 3242.04 | 3206.17 |

H2 still narrowed the imbalanced workload's service spread: median least/most
service was 93.83/104.74 ms versus H1's 89.98/114.82 ms in one LLC, and
94.19/108.26 versus 89.98/114.81 ms across LLCs. The accepted-handoff rule is not
free: this final same-LLC balanced case had a median 509.5 timer expirations and
528.5 sent IPIs, above the earlier pre-commitment four-CPU matrix. Correctness,
event count and dispatch locality must be evaluated together.

### Final process-hint comparison and validation

`build/scheduler-dispatch-group` passed eight four-vCPU runs with hints off/on,
same/split LLC placement and reversed variant order. These use the corrected
sequential streaming case, unlike the earlier private-random-access experiment.
Medians of six measured samples per cell are:

| Workload, million operations per 400 ms | Off, same LLC | On, same LLC | Off, split LLC | On, split LLC |
| --- | ---: | ---: | ---: | ---: |
| Shared data | 28.49 | 29.27 | 29.64 | 66.10 |
| Sequential streaming reads | 2639.97 | 2675.08 | 3254.32 | 3121.26 |

Shared-data locality improved substantially across LLCs, but split-LLC streaming
fell about 4.1%. Individual shared-data samples also varied materially: hint-on
split-LLC samples ranged from 37.74 to 69.06 million operations. The evidence
supports retaining `SCHED_GROUP_LLC=0` by default, with the mechanism available
for applications and later workload-driven investigation.

All five follow-up stages are implemented and qualified within the documented
limits. Final validation includes:

- Full host regressions, ASan/UBSan policy/allocator/lock checks, 1,357 exact rate
  comparisons, production GPR audits, formatting and whitespace checks.
- H1 and H2 full functional matrices at 1/4/16/32 CPUs, sparse APIC IDs, optional
  group hints, forced reference clock/xAPIC/countdown/HLT, SMT with XSAVEC, and
  production ring-3/keyboard boots. These include the existing userspace, IPC,
  synchronization, lifecycle, signal and CET regressions. H1's matrix is in
  `build/scheduler-final-h1`; its subsequent 32-CPU rerun is
  `build/scheduler-qualified-h1-32.log`. The final H2 matrix, including accepted
  dispatch commitments, is `build/scheduler-dispatch-qualified-h2`.
- FIFO and topology-disabled H1 functional/GPR regressions in
  `build/scheduler-final-fifo-*` and `build/scheduler-final-topology-off-*`.
- Twenty-four final sequential pinned performance runs across the two H1/H2
  matrices and the group-hint matrix above. All final progress, counter,
  workload-completion and affinity checks passed. Earlier failed runs remain
  preserved and are not counted as passes.

`build/scheduler-dispatch-validation.log` records completion of the final pipeline;
`build/scheduler-dispatch-host.log` and the per-matrix manifests/logs retain its
commands and results. Generated artifacts stay outside Git. These historical
scheduler tests did not exercise active PCID or WAITPKG. Subsequent N100 coverage
is recorded in design.md and synchronization.md; these results are not
measurements of those features on the N100. Remaining work is workload-driven tuning and research—especially H2
churn/relocation costs, broader process-hint evidence, SMT capacity weighting and
NUMA—not unfinished steps in this five-stage implementation.
