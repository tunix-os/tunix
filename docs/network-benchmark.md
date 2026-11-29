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

Retained evidence includes:

- Image, source and QEMU hashes; revision/diff, launch command and host topology/load.
- Guest stack/NIC placement and host affinity before/after measurements.
- Per-sample throughput, p50/p99 latency, direct completion and wait counts.
- Separate application/stack/NIC CPU and resident-memory snapshots, retrying
  explicitly unavailable process publications outside the timed interval.
- Cross-owner frame handoffs/drops, private queue peak occupancy/publication
  pressure, and each NIC pair's RX/TX/drop/peak-TX counts. Pressure is a failed
  enqueue attempt, not necessarily packet loss: callers may retry.
- Protocol deadline lateness at owner-turn entry. Zero/immediate local work is
  excluded; this is not an interrupt timer accuracy measurement.
- Native Linux peer CPU/RSS and QEMU thread CPU ticks. vCPU user ticks include
  guest execution; they must not be called pure emulator overhead. Non-vCPU
  helpers and the peer are measured separately.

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
and `--require-backend waitpkg` when calling the runner directly. The retained
measurements come from the AMD host with virtual NICs.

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

On the 9950X with two same-LLC vCPUs and two owners, reducing 128 brief waits to
one raised median shared 1-KiB/depth-eight UDP wire throughput from 3,406 to
6,576 exchanges/s and TCP from 2,859 to 4,520. Four waits gave 5,799/4,182;
mediated results stayed near 5,170/3,850. These are five-sample echo results,
not line-rate estimates. Batching gave only small gains (6,796/4,621) and remains
optional rather than claiming a repeatable throughput win.

A separate five-repeat host checksum microbenchmark pinned to CPU 1 measured
median 1-KiB time of about 14.2 ns for the reference versus 11.5 ns for AVX2;
256-byte, 1,500-byte, 8-KiB and 65,535-byte inputs also improved. Small 64-byte
headers remained on the reference loop and varied by roughly 0.1 ns. The full
service comparison showed no clear checksum throughput gain: scheduling and
transport costs dominate these workloads. Scalar and AVX2 versions both pass
byte-oracle, odd segmentation and guard-page extent checks under ASan/UBSan.

`make benchmark-network-checksum NETWORK_CHECKSUM_CPU=1` reproduces the local
algorithm comparison on an AVX2-capable host. Run it separately from all VMs and
builds; it reports nanoseconds per complete checksum, not cycles or throughput
for the network stack.

Tuning evidence is under `build/network-n7-benchmark/tune-*`, with the local
checksum measurements in `build/network-n7-checksum-micro.log`. Final placement
measurements are recorded below; regression qualification is tracked separately.
Do not interpret these bounded echo workloads as a maximum line-rate, many-core,
Internet congestion-control or general deployment result.

## Final placement results (9950X)

All fifteen runs passed with the selected defaults: one brief wait, AVX2 large-block
checksums and immediate virtio notifications. Each used two vCPUs, two protected
NICs and 65 samples. The table reports median exchanges/s for 1-KiB/depth-eight
wire traffic; each cell is **mediated / shared-eligible**.

| Owners | Placement | UDP | TCP | TCP connections/s |
| --- | --- | ---: | ---: | ---: |
| 1 | same | 5,098 / 5,690 | 3,811 / 3,599 | 1,122 |
| 1 | split | 4,477 / 5,124 | 3,464 / 3,003 | 957 |
| 1 | smt | 4,716 / 5,009 | 3,292 / 2,880 | 942 |
| 2 | same | 5,073 / 6,595 | 3,904 / 4,640 | 1,131 |
| 2 | split | 4,308 / 5,948 | 3,347 / 4,187 | 947 |
| 2 | smt | 4,252 / 5,835 | 3,208 / 3,861 | 923 |
| 4 | same | 4,575 / 6,502 | 3,426 / 4,416 | 999 |
| 4 | split | 3,566 / 5,608 | 2,743 / 4,074 | 812 |
| 4 | smt | 3,619 / 5,625 | 2,666 / 3,908 | 805 |
| 8 | same | 2,459 / 5,784 | 1,961 / 4,557 | 611 |
| 8 | split | 1,773 / 5,003 | 1,439 / 4,022 | 443 |
| 8 | smt | 1,894 / 4,884 | 1,478 / 3,901 | 459 |
| 16 | same | 1,019 / 5,224 | 854 / 4,313 | 264 |
| 16 | split | 794 / 4,343 | 674 / 3,784 | 208 |
| 16 | smt | 803 / 4,402 | 677 / 3,820 | 203 |

Same-LLC shared UDP accounting separates the processes below. CPU is median
user+kernel microseconds per completed exchange; resident RAM is the largest
post-sample publication for that workload. IRQ attribution remains separate in
the raw records. NIC columns sum the two independent services. These are not
peak-memory or exclusively packet-processing measurements.

| Owners | App CPU µs | Stack CPU µs | NIC CPU µs | App RAM MiB | Stack RAM MiB | NIC RAM MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 29.66 | 150.51 | 47.08 | 0.34 | 13.45 | 1.13 |
| 2 | 22.99 | 155.38 | 54.43 | 0.35 | 14.66 | 1.54 |
| 4 | 26.25 | 155.62 | 61.80 | 0.37 | 28.98 | 2.73 |
| 8 | 32.72 | 153.81 | 82.14 | 0.41 | 57.60 | 4.87 |
| 16 | 42.68 | 161.17 | 83.99 | 0.49 | 115.74 | 9.11 |

All runs recorded zero NIC/steering drops and 1063 failed private-queue enqueue
attempts; the largest private-lane occupancy was 32/32. Every negotiated NIC
pair carried RX and TX traffic. Protocol turn-entry sampling observed 673 late
finite deadlines, with a maximum of 1.706 ms across these runs. Zero
counts in lighter runs do not establish a timer latency bound.

These results support retaining the two-owner default for this two-vCPU workload. More owners
allow independent flows and queues but add scheduling, wakeup and retained-pool
costs. The shared path avoids much of the mediated admission cost; the one-owner
TCP case still loses to mediation. Competing application threads share one owner
lane and can fall back, but this comparison does not isolate the cost of that contention. Split LLC and SMT generally lose to separate cores
sharing an LLC. No many-core linear-scaling or physical-NIC claim follows.

The stack dominates guest CPU in this profile. Each NIC still has one remapped
MSI-X route with worker wake fanout, and provider command/readiness publication
uses a broker dispatcher. Neither is a central packet-state lock, but both remain
notification/control-plane costs. Established TCP lookup is tuple-sharded; listener
admission is distributed and metadata can grow beyond the old per-port ceiling.
Further per-queue interrupt routing and notification coalescing require separate
measurements, not larger queue counts alone.

Raw evidence lives under `build/network-n7-benchmark/final-owners*-*`: serial,
source/image hashes, QEMU commands, host topology/load, before/after affinity,
per-sample latency/CPU/RSS and Linux peer/QEMU CPU accounting. Saved images are
under `build/network-n7-images/final*`. The native Linux peer is workload support;
its CPU and QEMU helper time are separate from guest process accounting.

## Final regression qualification

The final kernel passed the complete host suite; native userspace through required
MWAITX, AUTO and masked-fallback service profiles; BIOS/UEFI stream bindings and
BusyBox ext2-root shells; and USB shells with both IOMMU vendors. Two sixteen-pair
NICs with sixteen socket owners passed BIOS/UEFI and two remapping engines under
both AMD-Vi and VT-d. Mixed e1000e/virtio passed one-owner and four-owner/unequal-pair
fixtures. Linux and FreeBSD 15.0-RELEASE peers passed TCP interoperability.

The live fixtures include grouped membership/rights/revocation, retired wire-ID
refusal, inert fork mappings, CLONE_VM fallback and unknown-request no-replay.
They repeatedly stop/resume every provider task before testing paused-provider
I/O. Host extent tests cover both checksum implementations; parser-negative tests
reject incomplete or unqualified evidence. The final fifteen performance runs
include the shared-event and signal-stop fixes, with all 975 samples accepted.

Regression commands/results are indexed in `build/network-n7-final-regression.log`;
platform transcripts are retained in `build/network-n7-results/final-mq16-*` and
individual `build/network-n7-final-*.log` files. FreeBSD peer identity/transcripts
remain in `build/nic-multi/freebsd-results`. This closes N7's bounded virtual
qualification. Normal boot/configuration is documented in
[network administration](network-configuration.md); physical-NIC deployment remains
separate work.

## IPv6 comparison (November 11, 2026)

`NETWORK_BENCH_FAMILY=4/6` selects otherwise identical workloads. Two sequential
9950X KVM runs used two vCPUs (host CPUs 1/2), helpers 0/8/16/24, two logical
network owners, two application clients, two virtio queue pairs per NIC, AMD-Vi
and GCC full LTO. Required
MWAITX/common-TSC/CPL3 checks, verified affinity and all 65 samples passed per
family. All four NIC queues carried TX/RX with zero drops. Host links start only
after guest RX enrollment; static IPv6 peers disable implicit address generation
and router discovery. This excludes pre-enrollment host chatter in both families.

Medians of five samples, operations/second (one payload direction):

| Workload | Dispatch | Bytes/depth | IPv4 | IPv6 | IPv6 change |
|---|---|---|---:|---:|---:|
| loopback UDP | copied | 64/1 | 9032 | 8910 | -1.3% |
| loopback UDP | copied | 1024/8 | 8634 | 8665 | +0.4% |
| loopback UDP | direct | 64/1 | 12211 | 12262 | +0.4% |
| loopback UDP | direct | 1024/8 | 11214 | 11957 | +6.6% |
| wire UDP | copied | 64/1 | 4549 | 4941 | +8.6% |
| wire UDP | copied | 1024/8 | 5907 | 5926 | +0.3% |
| wire UDP | direct | 64/1 | 4867 | 5050 | +3.8% |
| wire UDP | direct | 1024/8 | 7702 | 7921 | +2.8% |
| wire TCP | copied | 64/1 | 4042 | 3828 | -5.3% |
| wire TCP | copied | 1024/8 | 5498 | 5461 | -0.7% |
| wire TCP | direct | 64/1 | 4032 | 4012 | -0.5% |
| wire TCP | direct | 1024/8 | 7390 | 7281 | -1.5% |
| TCP churn | copied | 64/1 | 1354 | 1363 | +0.6% |

Artifacts are under `build/ipv6-comparison/{ipv4,ipv6}/`: raw samples, per-process
CPU/RSS deltas, timer/queue counts, build/source fingerprints, host topology and
affinity evidence. These are emulator comparisons with a native Linux peer,
not physical NIC throughput. The multiqueue split removed an initial IPv6
queue-zero bottleneck; ordinary production owners remain scheduler managed.

## N100 physical IPv4/IPv6 observation

The November 11 [physical run](n100-hardware.md#ipv6-and-dhcpv6-endpoint-qualification-2026-11-11)
used the Realtek NIC and a Ryzen Linux HTTP peer over the existing consumer
Ethernet/Wi-Fi LAN. Sequential 64-MiB discard medians were Linux 5.313/5.099 s
(IPv4/IPv6, three samples each) and Tunix 6.731/7.111 s (six samples each across
two boots). Tunix used GCC full LTO and scheduler-managed placement. Both boots
refused local common-TSC qualification and selected ACPI-PM, so these are
fallback-path observations, not required-WAITPKG throughput qualification.
The comparison includes Wi-Fi variation and does not isolate the cause of the
remaining gap. Raw samples and clock evidence are in `build/ipv6-native/`.
