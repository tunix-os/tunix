# Scheduler comparison and measurement workflow

CPU-local EEVDF with bounded LLC assistance (H1) is the development default.
`SCHED_LLC_ASSIST=0` selects the local baseline; `SCHED_POLICY=fifo` and
`SCHED_POLICY=eevdf-shared` retain FIFO and shared-LLC EEVDF (H2) comparisons.
Topology-aware placement is enabled; measured process hints (`SCHED_GROUP_LLC=1`)
remain optional and off by default. Both H1 and H2 are integrated. Their
accounting and ownership contracts are in [scheduler-model.md](scheduler-model.md);
[scheduler-plan.md](scheduler-plan.md) lists current scope and remaining work.

Past candidate comparisons and default-selection rationale are consolidated in
[historical notes](historical_notes.md#final-amd-scheduler-comparisons). They
predate later task scaling and are not N100 performance evidence.

## Host placement and measurement protocol

On the four-core N100, use two vCPUs and run VMs sequentially without concurrent
builds or stress. It has one LLC and no SMT. The same/split-LLC matrix in
`tools/scheduler_compare.py` requires a different host with at least two LLCs;
its default CPU count does not make that matrix available on the N100. Use a
single-profile runner with explicit vCPU/helper affinity on this host. Preserve
common-TSC qualification and verified affinity reports.

`tools/qemu_affinity.py` discovers allowed online CPUs and validates reciprocal
cache/sibling masks. It chooses one hardware thread per core and reserves helper
cores. The runner starts QEMU paused, identifies actual vCPU TIDs through QMP,
assigns singleton affinities and verifies all child threads before boot.
It records QMP topology properties as well as host topology. Synthetic guest
topology alone is not evidence of physical placement; the actual affinity is.
The controlled scheduler suite also validates guest CPUID cache discovery against
the physical pin assignment.

The guest emits a pre-measurement checkpoint. The runner pauses QEMU, repins
late-created helpers and verifies all threads before resuming. Missing the
checkpoint or failing final affinity checks rejects the run. These snapshots do
not continuously trace host threads or exclude unrelated processes/interrupts.
Kernel diagnostics printed before placement are not pinned benchmark evidence.
Use immutable images and fresh output directories; alternate variant/profile
order across repetitions and retain source/image hashes, commands and raw data.

## Reproduction

`make benchmark-scheduler` builds the controlled performance image;
`benchmark-scheduler-baseline` builds the FIFO IPC comparison. Both full placement
matrices require suitable multi-LLC hardware. `tools/scheduler_variants.py` accepts
already-built images and validates policy/dispatch-protection markers rather
than trusting a label. Build variants before measured runs, then run sequentially.

For a two-vCPU N100 single-profile measurement:

```sh
make -j2 disk check-gpr BUILD_DIR=build/sched-h1 SCHED_POLICY=eevdf \
  SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1 SCHED_BENCHMARK=1 SCHED_EXTENDED=1
python3 tools/scheduler_benchmark.py --disk build/sched-h1/images/tunix.img \
  --cpus 2 --topology 2,sockets=1,cores=2,threads=1 --memory 512M \
  --policy eevdf-llc --protect-ns 50000 \
  --vcpu-cpus 1,2 --helper-cpus 0,3 --output build/sched-n100-new
```

The extended root benchmark target selects 512 MiB (`SCHED_COMPARE_MEMORY`
overrides it); direct runners require adequate memory explicitly. On a supporting
multi-LLC/SMT host, variant comparison can use `--cpus 8 --smt --repeats 2`.
Select helper cores from that host's topology; N100 CPU numbers are not portable.
`taskset` from util-linux is required for pinning.

## Controlled scheduler suite

`make benchmark-scheduler SCHED_COMPARE_OUTPUT=build/scheduler-controlled-new`
builds a separate `PERF_TESTS=1 SCHED_BENCHMARK=1` image, with scheduler debug
checks disabled for measurement. Its matrix uses the IPC baseline's interleaved
host profiles. `tools/scheduler_compare.py --suite scheduler` accepts an
already-built image. The runner verifies `fifo`, `eevdf-local`, `eevdf-llc` or `eevdf-shared`
against the expected image policy. Records retain warmup sample 0; summaries use samples 1–3.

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
Guest cache capacity may be synthetic even when membership matches host
placement; do not use it to claim native cache-size behavior.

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
Topology placement prefers idle physical cores; optional process LLC hints
are implemented separately. SMT capacity weighting, burst-adaptive requests,
NUMA placement and global fairness guarantees remain outside this policy.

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

## H2 and extended comparison contracts

H2 owns one accounting domain per known LLC and retains each running slot until
its CPU acknowledges off-stack retirement. Unknown topology uses singleton
domains. Queued domain locks, accepted dispatch commitments, occupied movable
member scans, useful-event timers and affected-assignment IPIs are implemented.
Compact preallocated scratch serves multi-CPU domains; no scratch is needed for
singletons. See the model document for integer rates, lock order and event floors.
H2 remains bounded to 128 members; H1/FIFO admission defaults and scaling limits
are specified in [task scalability](task-scalability-plan.md).

`SCHED_EXTENDED=1` adds weighted/sustained compute, shared data, sequential
streaming, affinity churn and many-producer fan-in. Weighted tests use internal
1:2:4:8 weights; no userspace weight API follows. Shared data uses dependent
random reads; streaming reads private buffers sequentially with a checksum.
Neither workload is a conformant external benchmark or an application forecast.
The output marker `streaming_seq=1` distinguishes this workload from old data.

`make test-scheduler-smp SCHED_POLICY=eevdf-shared` runs sequential functional
coverage at 1/4/16/32 CPUs, sparse APIC IDs, optional group hints, forced reference/
xAPIC/countdown/HLT, XSAVEC/SMT and production ring 3. Use a fresh
`SCHED_QUALIFICATION_OUTPUT` directory. Run the same matrix for H1 after shared
scheduler changes. Oversubscribed functional boots are not performance evidence.

## Remaining experiments

- H2 affinity-change allocation, unnecessary relocation, fan-in overhead and
  lock/event costs, preserving accepted handoffs and exact accounting.
- Broader process-hint evidence, including streaming regressions and overloaded
  sharing groups, before enabling hints by default.
- SMT/heterogeneous capacity weighting and NUMA, each requiring its own model
  and hardware qualification. Equal logical capacity is the current assumption.
- Longer sustained workload/tail studies and explicit instrumentation-cost
  comparisons. Request adaptation and service handoff remain separate proposals.

Keep per-thread service distributions and unrelated-work progress alongside
aggregate throughput. A shorter maximum runnable wait in one fixture is neither
a global fairness proof nor a hard latency bound.
