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
`SERVICE_BENCH_REQUIRE_BACKEND=mwaitx USER_TEST_CPU_PM=1`; the N100 QEMU checkout
remains unchanged and supplies no MWAITX execution evidence.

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
positive transferred bytes. They exclude client setup, close, clock, futex and
allocator syscalls; dispatcher counts include HELLO/READY/OFFER. Shared mode still
sends SUBMIT/ACCEPTED/TERMINAL/RELEASE records. Exactly 160 bytes travel in each
direction per measured shared request, versus 160 + payload bytes for copied mode.
This is record traffic, not total memory-copy work: shared mode still copies client
input and snapshots it privately before acceptance. Payload verification remains
real work in both modes.

Peak logical requests and configured shared-pool/snapshot bytes are recorded.
They exclude the fixed service object (which retains copied storage even in shared
mode), libc/kernel bookkeeping, stacks, allocator caching and lazy residency.
They are not physical-memory high-water measurements. Page-fault counts, detailed
copy attribution and per-worker rather than aggregate CPU distribution remain
instrumentation extensions; no kernel ABI was changed for this baseline.

## N100 results, 2026-10-20

Two sequential complete runs passed all 180 samples each, using verified host
CPU affinity, active PCID and qualified WAITPKG. Local evidence is
`build/service-benchmark/final-1/` and `final-2/`. Each hardware sample recorded
worker hardware attempts and zero PAUSE fallback. All mixed samples recorded
busy-client and compute progress. The tables show the range of the two run medians,
not statistical confidence intervals.

Isolated 1024-byte requests, depth 8:

| Backend | Payload mode | Requests/s | Sample p99 median (µs) |
| --- | --- | ---: | ---: |
| AUTO | copied | 37,923–38,390 | 221.0–268.9 |
| AUTO | shared | 39,694–42,171 | 204.0–214.7 |
| PARK | copied | 42,104–42,731 | 184.1–195.3 |
| PARK | shared | 43,693–44,226 | 184.3–224.1 |
| WAITPKG | copied | 33,715–41,114 | 211.0–268.1 |
| WAITPKG | shared | 41,819–41,863 | 197.7–212.7 |

Sparse 1024-byte requests, depth 1, with busy client and compute load:

| Backend | Payload mode | Sparse requests/s | Sample p99 median (µs) |
| --- | --- | ---: | ---: |
| AUTO | copied | 4,843–4,904 | 392.7–1,712.1 |
| AUTO | shared | 5,280–5,747 | 389.7–520.9 |
| PARK | copied | 5,308–5,384 | 438.3–1,305.8 |
| PARK | shared | 4,509–5,796 | 308.6–1,473.0 |
| WAITPKG | copied | 4,951–6,283 | 313.2–1,495.5 |
| WAITPKG | shared | 4,918–5,385 | 433.2–1,203.1 |

The baseline shows that shared payloads reduce transport bytes while retaining
control-call and scheduling costs. PARK is competitive; explicit WAITPKG is not a
uniform win. Mixed-load tails vary substantially even with pinning, and backend
rankings change between runs. These observations do not justify a new AUTO rule,
scheduler handoff, or a claimed fairness/latency bound. Preserve the current wait
policy and repeat on AMD MWAITX before generalizing across architectures.

Further optimization should start with longer sustained samples and attribution
of copies, page faults and resident memory. Any handoff experiment must compare
both isolated throughput and sparse/compute progress against this ordinary-wake
baseline, retaining the lifecycle and failure tests.
