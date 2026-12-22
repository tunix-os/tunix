# Network scaling measurements

The N7 harness measures the application, network service and two protected modern
virtio NIC services together. It uses exactly two KVM vCPUs and a native Linux echo
peer in an explicit fresh `unshare -Urn` network namespace. It neither configures
host interfaces/routes nor sends packets to an external network. Logical owner
count is concurrency, not a claim of that many dedicated cores. The explicit
`NETWORK_BENCHMARK=1` image pins stack/NIC workers for this comparison; ordinary
builds leave worker placement to the scheduler. Historical pinned measurements
must not be described as current production placement.

## Workloads and interpretation

For 1/2/4/8/16 socket owners, the guest runs at least two application threads,
each affined to a verified guest CPU. There are equal numbers of negotiated NIC
queue pairs. Normal TAP flow selection determines incoming queues; RSS/offloads
and the functional test's forced queue mapping are disabled.

Before warmup, the harness waits for the full production IPv4 ID recovery
interval through the typed management API. This startup delay is excluded from
measurements; it is not shortened by the benchmark build.

Five samples compare raw mediated calls with libc's shared-eligible path, alternating
order. Each client warms 16 exchanges, then completes 128 validated echoes with
64-byte/depth-one or 1024-byte/depth-eight payloads. Workloads cover UDP loopback,
UDP across each NIC, and persistent TCP across each NIC. A separate mediated
TCP connection-churn workload includes connect, echo, peer-first FIN and close.
The Linux peer initiates FIN so this measures admission rather than deliberately
exhausting Tunix's bounded TIME_WAIT storage. Churn is not a claim of direct
control-plane bypass.

A retained, idle socket keeps the application's mapping group alive between
samples. Individual measured sockets still enroll/retire normally. This avoids
turning the test into exhaustion of intentionally inert retired VM regions.
Shared eligibility does not guarantee every call is direct: busy owner lanes and
no-effect EAGAIN use ordinary fallback. Diagnostic-only libc counters record
successful direct calls and the runner rejects a nominal shared sample with none.

Wall time includes client close/join; latency starts at send (connect for churn)
and ends at validated receipt. Reported payload throughput counts one direction,
not Ethernet line rate. Five-sample summaries are descriptive, not confidence
intervals. Linux peer scheduling, QEMU TAP processing and guest scheduling all
contribute to wire latency.

## Evidence gates

Each role must report common-TSC/CPL3 qualification for the explicitly required
MWAITX or WAITPKG backend. Joined stack and driver workers must record actual
hardware attempts and zero PAUSE fallback. Shared application samples must also
record hardware execution. Required selection cannot enable an unqualified CPU
instruction.

QMP maps and pins the two vCPU threads. During the guest's premeasurement grace
interval the runner pauses QEMU, moves late-created KVM helpers to helper CPUs,
and verifies all masks before resuming. Missing that gate rejects the run.
Post-run verification rejects later affinity drift. Placement prevents migration;
it does not reserve host cores or remove unrelated work. Do not run builds or
other VMs during measurements.

| Evidence | What to look for |
| --- | --- |
| Reproduction | Image, source and QEMU hashes, revision and diff, launch command, host topology and load, guest stack/NIC placement and host affinity before and after measurement. |
| Application | Per-sample throughput, p50/p99 latency, direct completions and waits. |
| CPU and memory | Separate application, stack and NIC CPU and resident-memory snapshots. Retry unavailable publications outside the timed interval. |
| Packet path | Cross-owner handoffs and drops, private queue peak occupancy and each NIC pair's RX, TX, drops and peak TX. An unsuccessful enqueue counts as pressure even when a retry delivers the frame. |
| Protocol timers | Lateness at owner-turn entry, excluding zero or immediate local work. This measures when the owner ran. |
| Host cost | Separate Linux peer CPU/RSS, QEMU helper ticks and vCPU ticks. vCPU user ticks include guest execution. |

The evidence parser rejects missing/duplicate workloads, accounting records,
unqualified waits, unexercised NIC queues, drops and placement failures.
Functional test success alone is not accepted as performance evidence.
Owner queue reports identify the inline ring size separately from observed
peak occupancy. Peaks can exceed the inline size when a lane uses funded
overflow. The parser still accepts historical fixed-depth reports.

## Reproduction

`make benchmark-network NETWORK_OWNERS=2` builds the isolated image and Linux
peer, then runs the benchmark. `NETWORK_BENCH_VCPU_CPUS`,
`NETWORK_BENCH_HELPER_CPUS`, `NETWORK_BENCH_BACKEND`, `NETWORK_BENCH_VENDOR` and
`NETWORK_BENCH_OUTPUT` select placement, backend and output. The default backend
comes from `QEMU_WAIT` and selects the same instruction in the guest image.
The guest reports the IPv4 recovery interval after network admission and before
the first sample. The benchmark retains the production 120-second interval and
excludes it from measurement.

Equivalent low-level entry points are:

```sh
cc -O2 -Wall -Wextra -Werror -pthread tools/network_benchmark_peer.c -o build/network-benchmark-peer
make -j32 network-benchmark-images NETWORK_OWNERS=2 NIC_QUEUE_PAIRS=2
unshare -Urn python3 tools/network_benchmark.py \
  --disk build/network-benchmark/images/tunix.img --owners 2 \
  --vcpu-cpus 1,2 --helper-cpus 0,8,16,24 --require-backend mwaitx \
  --output build/network-results
```

Those CPU numbers apply to the development 9950X. Recheck host topology first;
use 1/9 for split LLC and 1/17 for SMT there. On the N100 use 1/2, helpers 0/3
and `--require-backend waitpkg` when calling the runner directly.

## Tuning controls

`NETWORK_DIRECT_SPINS=1` is the network-specific default; the common stream
adapter retains its existing budget. Values 1/4/8/32/128 permit explicit comparison.
A wait attempt still uses the qualified hardware helper, followed by kernel
parking/notification; it does not imply permanently spinning workers.
`NETWORK_CHECKSUM_AVX2=1` enables the bounded large-block checksum implementation
when the build enables AVX2; zero selects the compiler-vectorizable reference.
`NIC_BATCH=0` retains immediate virtio notifications. The optional value one flushes
once per bounded RX/TX turn; raw control-path transfers still flush immediately.
E1000e ordering is unchanged. Each result records all three selected settings.

`make benchmark-network-checksum NETWORK_CHECKSUM_CPU=1` reproduces the local
algorithm comparison on an AVX2-capable host. Run it separately from all VMs and
builds; it reports nanoseconds per complete checksum, not cycles or throughput
for the network stack.

Do not interpret these bounded echo workloads as a maximum line-rate, many-core,
Internet congestion-control or general deployment result.
