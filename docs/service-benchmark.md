# Whole-service baseline

`make -j2 benchmark-service` measures the reference service using ordinary EEVDF,
copied seqpacket control and a fixed dispatcher/two-worker pool. It does not add
scheduler handoff or direct-ring service multiplexing. The same runtime and client
used by the production demo are compiled with SELF_TESTS=0/SCHED_DEBUG=0 and
PERF_TESTS=1. Diagnostic instrumentation is excluded from ordinary production.

## Reproduction and evidence gates

On the N100:

```sh
make -j2 benchmark-service SERVICE_BENCH_OUTPUT=build/service-benchmark/run-1
# After the build/first VM has finished, repeat the same image without rebuilding:
python3 tools/service_benchmark.py --disk build/service-benchmark/images/tunix.img \
  --output build/service-benchmark/run-2
```

The runner always uses two vCPUs and pins them to host CPUs 1/2, with QEMU helpers
on 0/3. It verifies affinity before boot, at a pre-measurement checkpoint (including
late helpers), and after measurements. Pinning does not exclude unrelated host
processes/interrupts or eliminate frequency and scheduling variation. Keep runs
sequential with no concurrent builds/stress. Use `SERVICE_BENCH_VCPU_CPUS` and
`SERVICE_BENCH_HELPER_CPUS` only when the host topology requires different cores.

The required backend defaults to WAITPKG. A qualified common TSC, CPL3 usable bit
and nonzero worker hardware-helper attempts with no participant PAUSE fallback are
required for every explicit hardware sample. PARK must have no brief-wait attempts.
The script rejects missing/duplicate samples, wrong workload geometry, malformed
latencies, absent mixed-load progress and unexpected steady-state record-byte
counts. A host test exercises these rejection paths. Unavailable hardware cannot
produce a successful comparison. Supporting AMD uses
`SERVICE_BENCH_REQUIRE_BACKEND=mwaitx USER_TEST_CPU_PM=1`; the maintained fork supplies guarded native MWAITX passthrough. On the 9950X
set helpers to `0,8,16,24`; see [AMD validation](amd-validation.md) for placement
and measured results.

Output contains raw serial, affinity reports, metadata and parsed results JSON.
Metadata records source hashes (including uncommitted sources), source diff, kernel
image hash, QEMU version/revision, host CPU and exact launch command. Failed runs
retain diagnostics but no successful results file. Generated evidence stays under
BUILD_DIR and is not committed.

## Workloads and interpretation

Each of five samples creates a fresh service and connection, warms 32 requests,
then measures 128 transforms. AUTO, PARK and the qualified hardware backend are
interleaved with transport order rotated between samples. Isolated cases compare
64- and 1024-byte copied/shared payloads at outstanding depths 1 and 8, plus a
65536-byte shared case at both depths. Shared pools negotiate the tested payload
size, eight slots and page-rounded strides. Copied setup always offers its 1024-byte
maximum. There are 30 isolated workload groups, with five samples each.

Six mixed groups use a 1024-byte sparse client at depth 1 alongside an eight-request
busy client and an unrelated compute thread. The busy client has its own connection
and event-loop owner; computation does not voluntarily yield. Both stay active
through the sparse client's measured interval. Their progress counters must advance
inside that interval. Sparse throughput/tails are reported alongside busy completion
counts and compute batches, not interpreted as an equal CPU-share guarantee.

Launch time covers scope/pipes/fork through listener publication. Setup time covers
connection/authentication/handshake/mapping (and any remaining worker startup).
Steady elapsed time includes submits, ordered result collection, byte validation,
RELEASE and clock reads. Per-request latency starts before submit and ends when
the client collects the result; it excludes that result's subsequent validation
and RELEASE. Depth-eight collection order can delay observation of results already
ready. This is neither one-way transport latency nor worker execution latency.
Shutdown time includes client cleanup, busy-thread joins when applicable, service
worker joins, process reap and scope cleanup.

Each sample reports nearest-rank p50/p95/p99/max of 128 observed request latencies.
Summary p99 is the median of five sample p99s, not a pooled percentile or confidence
bound. This small baseline is insufficient to characterize rare tails.

Client wait/transport/scheduled-time counters cover the measured 128 requests.
Worker sums and dispatcher counters span their loops, including setup/warmup and
shutdown; worker scheduling numbers aggregate two threads. Busy-client counters
span its lifetime, while `busy_measured_requests` and compute batches cover the
sparse interval. Busy completion counts publish in batches of eight, so interval
boundaries can shift attribution by one batch; they are not per-request execution
timestamps. Guest scheduled time is not host CPU residency. Wait counters
count helper attempts, not retired instructions. Statistics snapshots themselves
add diagnostic overhead, including a final snapshot under the worker mutex.

Transport counters count send/recv/poll attempts, including failed attempts, and
positive transferred bytes. `server_poll_calls` also counts the dispatcher's
combined event/FD waits; these calls may return immediately. Libc futex-park
counters exclude these native combined waits. Transport counters exclude client
setup, close, clock, futex and allocator syscalls; dispatcher counts include
HELLO/READY/OFFER. Shared mode still
sends SUBMIT/ACCEPTED/TERMINAL/RELEASE records. Exactly 160 bytes travel in each
direction per measured shared request, versus 160 + payload bytes for copied mode.
This is record traffic, not total memory-copy work: shared mode still copies client
input and snapshots it privately before acceptance. Payload verification remains
real work in both modes.

Peak logical requests and configured shared-pool/snapshot bytes are recorded.
They exclude the fixed service object (which retains copied storage even in shared
mode), its private completion-event page, libc/kernel bookkeeping, stacks,
allocator caching and lazy residency.
They are not physical-memory high-water measurements. Page-fault counts, detailed
copy attribution and per-worker rather than aggregate CPU distribution remain
instrumentation extensions; no kernel ABI was changed for this baseline.

## Interpretation and remaining work

The retained [2026-10-20 N100 baseline](historical_notes.md#whole-service-n100-baseline)
found competitive PARK performance and variable mixed-load tails; it did not
justify a new AUTO rule or scheduler handoff. These are past image-specific
measurements, not guarantees for later kernels.

Further optimization should start with longer sustained samples and attribution
of copies, page faults and resident memory. Any handoff experiment must compare
isolated throughput and sparse/compute progress against ordinary wakes while
retaining lifecycle/failure tests. Repeat on a qualified AMD MWAITX host before
generalizing across architectures.
