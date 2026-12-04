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

The required backend defaults to the host's native wait profile. A qualified common TSC, CPL3 usable bit
and nonzero worker hardware-helper attempts with no participant PAUSE fallback are
required for every explicit hardware sample.
The script rejects missing/duplicate samples, wrong workload geometry, malformed
latencies, absent mixed-load progress and unexpected steady-state record-byte
counts. A host test exercises these rejection paths. Unavailable hardware cannot
produce a successful comparison. The maintained QEMU fork supplies guarded
native MWAITX passthrough on supported AMD hosts. On the 9950X
set helpers to `0,8,16,24`; see [AMD validation](amd-validation.md) for placement
and measured results.

Output contains raw serial, affinity reports, metadata and parsed results JSON.
Metadata records source hashes (including uncommitted sources), source diff, kernel
image hash, QEMU version/revision, host CPU and exact launch command. Failed runs
retain diagnostics but no successful results file. Generated evidence stays under
BUILD_DIR and is not committed.

## Workloads and interpretation

Every sample starts a new service and connection, warms 32 requests and measures 128 transforms. The runner interleaves AUTO and qualified hardware waits and rotates transport order across five samples.

| Workload | Request geometry | What the runner checks |
| --- | --- | --- |
| Isolated (30 groups) | Copied or shared 64 and 1,024 bytes at depths 1 and 8. Shared also runs 65,536 bytes at both depths. | A shared pool negotiates eight page-rounded slots at the requested payload size. Copied setup offers its 1,024-byte maximum. |
| Mixed (six groups) | One sparse 1,024-byte client at depth 1, one busy client at depth 8 on its own connection and event-loop owner, and one compute thread that never voluntarily yields. | Busy completions and compute batches must advance during the sparse measurement. Report both alongside sparse throughput and tails. |

### What each time includes

| Interval | Start and end |
| --- | --- |
| Launch | Scope, pipes and fork through listener publication. |
| Setup | Connect, authenticate, handshake, map and finish any pending worker startup. |
| Steady state | Submission through ordered collection, byte validation, RELEASE and clock reads. |
| Per request | Immediately before submission through client collection. Subsequent validation and RELEASE are outside this interval. At depth eight a completed request can wait its turn for collection. |
| Shutdown | Client cleanup, busy-thread and worker joins, process reap and scope cleanup. |

Sample percentiles (p50/p95/p99/max) use nearest rank over 128 client-observed latencies. The summary p99 is the median of the five sample p99s. These short runs provide limited evidence about rare tails.

### Counter scope

| Counter | Population and interpretation |
| --- | --- |
| Client wait, transport and scheduled time | The measured 128 requests. Waits count helper attempts. Guest scheduled time can include host descheduling. |
| Workers and dispatcher | Whole loops including setup, warmup and shutdown. Worker time sums two threads. Snapshots add overhead, including a final snapshot under the worker mutex. |
| Busy progress | Busy-client counters cover its lifetime. `busy_measured_requests` and compute batches cover the sparse interval. Batched publication can shift attribution by eight requests. |
| Transport calls | Count send, receive and poll attempts (success or failure) and positive bytes. Dispatcher counts include HELLO/READY/OFFER and combined event/FD waits, even immediately ready waits. Libc futex-park counts exclude combined waits. Client setup, close, clock, futex and allocator calls are excluded. |
| Record bytes per direction | SUBMIT/ACCEPTED/TERMINAL/RELEASE cost 160 bytes per shared request or 160 plus payload size in copied mode. Shared still copies client input and takes a private snapshot. Both modes verify the payload. |
| Logical storage | Peak requests and configured pool/snapshot bytes. Excludes the fixed service object (including retained copied storage), completion-event page, bookkeeping, stacks, allocator caching and lazy residency. |

Resident-memory peaks, page faults, per-worker CPU distribution and detailed copy costs need separate instrumentation.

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
