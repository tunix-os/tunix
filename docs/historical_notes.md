# Historical notes

This file retains selected past measurements, decisions and diagnostic evidence.
It is not the current specification, a work queue, or a set of instructions to
repeat on the current host. Current contracts and commands live in the subsystem
documents linked below. Superseded progress reports, temporary defaults, resolved
bring-up failures and duplicated test logs have been removed; Git retains the
full earlier documents (the cleanup starts from `e4503ed`).

Paths under `build/` identify local generated evidence, not files distributed in
Git. A recorded pass applies to its stated image, platform and profile only.
Old AMD results do not qualify N100 performance; VM results do not qualify
physical device isolation. Recheck current host limits before reproducing work.

## CPU, boot and pthread bring-up

Before the mandatory CET baseline, Ryzen 9950X KVM runs exercised common TSC,
native monitor idle and live AVX-512 state, including forced XSAVEC. That profile
reported PCID absent; forcing PCID caused `#GP` at CR4.PCIDE. Later CET bring-up
used XCR0=0x207 and established kernel/user shadow stacks and PKRU preservation,
not AVX-512 execution. Keep these separate coverage claims.

The N100 subsequently passed active-PCID TLB/shootdown and userspace/Bash tests
on 2026-10-18. BIOS/VGA and OVMF/RGB keyboard/Bash checks, production boots and
5-GiB UEFI guests passed. These establish emulator behavior, not physical UEFI
qualification or an isolated PCID speedup. Current contracts are in
[design](design.md), [userspace](userspace.md) and [synchronization](synchronization.md).

Pthread bring-up on 2026-10-14–15 established lifecycle/TLS, futex retirement,
private synchronization, atfork and diagnostic accounting. Its fixed registries
and polling retirement design have been replaced by the dynamic identities and
CPU-local queues described in [task scalability](task-scalability-plan.md).
The intermediate event-driven BSP worker reduced a one-vCPU create/join sample
from about 1.08 ms to 66 us; detached creation did not improve uniformly. Those
timings describe the intermediate implementation, not today's queues. Evidence:
`build/retirement-{before,after}-{1,4,16}/` and `build/retirement-matrix.log`.

## AMD MWAITX experiment

On 2026-10-15 the Ryzen 5950X host exposed MWAITX natively, while KVM's supported
CPUID omitted it. An unpublished QEMU v11.1.2 patch exposed actual host support
only with `cpu-pm=on`, KVM interception-disable support and migration disabled;
no host kernel patch was needed. It had no TCG implementation. The patch was
not pushed and is absent from the maintained fork. Reimplementation and execution
qualification remain required before reusing that profile.

Full userspace/synchronization tests passed with MWAITX qualified at CPL3 on
1/4/16 vCPUs, with the one-CPU policy parking. Feature-masked/no-cpu-pm fallbacks
and production boot passed. Masking ordinary MONITOR also exercised the kernel's
MONITORX/MWAITX idle fallback.

Four-vCPU helper medians were 5,916 / 67,592 / 264,146 TSC ticks for budgets of
4,096 / 65,536 / 262,144 ticks. A producer's delayed store was observed on return
in 249/256 samples; a prechanged predicate returned in about 306 ticks. The long
budgets were experimental inputs, not production settings. Across one million
helper attempts, QMP counted 55,535 total KVM exits on four vCPUs and 78,364 on
sixteen. Background exits are included; this rules out one exit per wait in those
runs without attributing each exit to an instruction.

| Guest CPUs | Workload | Park ns/op | PAUSE ns/op | MWAITX ns/op |
| --- | --- | ---: | ---: | ---: |
| 4 | Semaphore ping-pong | 5947.90 | 5912.31 | 476.24 |
| 4 | Condition ping-pong | 6100.06 | 5919.40 | 2098.86 |
| 16 | Semaphore ping-pong | 6000.62 | 5972.92 | 464.61 |
| 16 | Condition ping-pong | 6012.68 | 5994.52 | 2057.61 |

These were medians of nine warmed VM samples. Repeats reproduced roughly
467–468 ns semaphore and 2093–2098 ns condition handoffs. Mutex/RW results were
mixed; independent controls varied. The early AUTO rule preferred hardware only
on handoff paths, later including condition metadata and mutex reacquisition.
It is superseded by the current backend/operation rule. These samples do not
establish energy savings, residency, or today's best MWAITX acquisition policy.
Evidence: `build/mwaitx-investigation/` and `build/stage6-bench/handoff-{4,16}`.
The [open AMD rebenchmark checklist](synchronization.md#follow-up-rebenchmark-auto-on-the-mwaitx-system)
remains active.

## N100 selective WAITPKG policy

The 2026-10-18 comparisons pinned two vCPUs to host cores 1/2 and QEMU helpers
to 0/3, with late-helper repinning and final affinity checks. Unrelated host work
and interrupts were not excluded. Unqualified common-TSC runs were rejected.
Two qualified hardware-first runs found forced WAITPKG slower than PAUSE for
shared mutexes (11–29%), mixed RW locks (20–34%) and longer mutex critical
sections (16–47%) across 2/4/8/16 guest workers. Two-thread semaphore handoff was
4.4–6.2 times faster with WAITPKG; condition handoff changed little.

Two qualified selective-policy repeats produced these pooled medians (18 samples
per cell, two workers). The controls come from the selective-policy runs:

| Workload | Hardware-first AUTO ns/op | Selective AUTO ns/op | PAUSE ns/op | Forced WAITPKG ns/op |
| --- | ---: | ---: | ---: | ---: |
| Shared mutex | 39.12 | 33.85 | 34.01 | 38.71 |
| Longer critical-section mutex | 174.12 | 129.92 | 128.92 | 184.27 |
| Mixed RW | 55.93 | 45.00 | 47.50 | 63.38 |
| Paired mutexes | 168.12 | 137.61 | 130.49 | 168.82 |
| Condition ping-pong | 7271.35 | 7274.06 | 7260.65 | 7285.98 |
| Semaphore ping-pong | 1348.06 | 1288.63 | 7179.57 | 1320.33 |

AUTO recorded zero hardware attempts in all mutex/RW workload groups and
399,775/382,938 attempts in condition/semaphore groups in the two runs.
Semaphore AUTO run medians varied from 1.03 to 1.79 us/op, illustrating remaining
scheduling noise even with pinning. These are instrumented KVM measurements,
not bare-metal or energy results. Samples, hashes and verified affinity are in
`build/host-review/pinned-selective-{2,3}`; the pooled table is also retained as
`build/host-review/pinned-wait-comparison.json`. Selective attempt 1 lacked common
TSC qualification and was stopped/excluded. The deliberate masked-feature
rejection is recorded in `build/host-review/pinned-required-masked`.

The resulting static AUTO exception uses PAUSE/futex for WAITPKG mutex/RW
acquisition, retaining hardware waits for events. It is not a per-object learner
or a claim of optimality on every Intel CPU. MWAITX was unavailable on the N100,
so its acquisition preference was left unchanged. See the current
[wait contract](synchronization.md#hardware-waits-and-qualification).

## Scheduler selection and rejected alternatives

The 2026-10-15–17 research considered FIFO, weighted virtual runtime, EEVDF,
ULE-like interactivity priorities and MuQSS-like common-time deadlines. Tunix
selected CPU-local EEVDF with bounded peer assistance (H1), retaining FIFO and
shared-LLC EEVDF (H2) as explicit comparisons. ULE informed topology/placement
separation; MuQSS motivated comparing shared dispatch and bounded peer search.
No foreign scheduler was imported wholesale.

The MuQSS review used linux-ck v7.2-ck1, commit
`66626778f448eae758bc35a587552a3ec1555e2a`, identifying itself as v0.31.
Its priority/common-time deadline ordering is not the weighted-service eligibility
rule implemented by tunix. A fixed-height skip list was not adopted: tunix's
augmented AVL index directly supports eligible-deadline selection. Additional
sleep boosts, automatic interactivity priorities, I/O-time CPU penalties and
client-to-service cross-charging were not adopted. Request adaptation and service
handoff require separate accounting and measurement, not implementation of that
old candidate list.

Reference sources retained for this decision: [MuQSS release](https://github.com/ckolivas/linux/releases/tag/v7.2-ck1),
[author design](https://www.mail-archive.com/linux-kernel@vger.kernel.org/msg1260699.html),
[EEVDF](https://kernel.org/doc/html/latest/scheduler/sched-eevdf.html), and
[ULE paper](https://papers.freebsd.org/2003/jeff-ule_scheduler/).
Version-specific research is historical; consult current source before reusing it.

## Final AMD scheduler comparisons

These 2026-10-17 results used a Ryzen 5950X with two eight-core LLCs, separate
helper cores, verified host/guest affinity, rotating variant order and immutable
images. Host frequency and unrelated execution were uncontrolled. Guest scheduled
time includes IRQs and host descheduling. They predate task-scalability changes,
active-PCID and WAITPKG coverage; they are not current N100 measurements.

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

### Process-hint comparison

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

The final H1/H2 functional matrices covered 1/4/16/32 CPUs, sparse APIC IDs,
forced backends and production ring 3. A prior SMT affinity-churn failure led to
accepted-dispatch commitments: a ready destination cannot be redirected after
its owner accepts a handoff. An earlier 32-CPU lock-progress failure led to H2's
queued domain lock. Neither fix relaxes off-stack ownership or promises a latency
bound under host descheduling. Final evidence is in
`build/scheduler-dispatch-qualified-h2`, `build/scheduler-final-h1` and
`build/scheduler-dispatch-validation.log`. Current methods and follow-ups live in
[scheduler comparison](scheduler-comparison.md) and [models](scheduler-model.md).

## AMD task-capacity qualification

Host: Ryzen 9 5950X, two eight-core LLC domains, 32 hardware threads; Linux
`7.2.10-waffle-xanmod1`, microcode `0xa20102b`, custom QEMU 11.1.2 with native
MWAITX passthrough. KVM uses `host,migratable=off,enforce=on,topoext=on` and
`cpu-pm=on`. Capacity runs use twelve physical cores split across both LLCs,
vCPUs pinned to `1–6,9–14`, helpers to `0,8,16,24`, and a 32-GiB guest. All
recorded capacity, placement and churn runs reported no host swapping.

### Task population and reclamation

`build/task-scale-qualified/manifest.json` records the final capacity ladder.
Both rounds at every population completed TLS/identity checks, directed lookup,
wake/run/retirement, charge recovery, timers and separate-process pipe handoffs.
Joined and detached rounds are shown separately; these are single-run capacity
measurements, not statistical estimates of a general workload's performance.

| Live application pthreads | Create p50, joined/detached (µs) | Directed lookup p50 (µs) | Wake/run/reclaim, joined/detached (s) |
| --- | --- | --- | --- |
| 256 | 380.8 / 386.4 | 2.53 / 2.37 | 0.08 / 0.07 |
| 1,024 | 389.7 / 392.6 | 2.69 / 2.77 | 0.34 / 0.28 |
| 4,096 | 396.2 / 399.7 | 2.85 / 2.85 | 1.26 / 1.22 |
| 16,384 | 399.7 / 402.6 | 3.04 / 3.09 | 5.24 / 5.36 |
| 65,536 | 401.7 / 398.2 | 3.17 / 3.32 | 20.58 / 24.65 |

At 65,536 application pthreads the process has 65,538 tasks including main/helper.
Peak physical use estimated as configured RAM minus free allocator pages is about
14.3 GiB (includes boot reservations; not process RSS). Global admission charges
are 13,185,547,008 bytes; user-shadow backing contributes 4,295,098,368 bytes.
First parked snapshot: managed reserved VA 2,218,180 pages, managed backing
2,086,983 pages, and extent metadata 381,661 physical pages. Extent metadata alone
costs about 1.46 GiB. `metadata_bytes` denotes metadata-ticket charges; Thread
charges bundle object/stack/xstate/three extent frames, so it is not a census of
all metadata. Do not sum overlapping charge and backing counters.

After both 64K rounds, process charges return to two tasks/402,208 bytes and
cleanup queued/held counters return to zero. Global charges plateau at 5,995,264
bytes and libc mappings at 2,387,968 bytes, including retained identity pages.
The final aggregate runqueue hold histogram has p99 at most 1,023 ns, with an
observed maximum of 160,164 ns; the maximum instrumented timer handler is 49,974
ns.

These are cumulative guest wall-time observations, including VM descheduling,
not hard real-time bounds. The 100-ms idle sample adds one timer IRQ for its own
sleep deadline. A 4096-thread deadline storm completes; no 65,536-simultaneous-timer
hardware claim is made (the host timer model tests 65,536 members).

`build/task-scale-placement/manifest.json` records three alternating repetitions
per placement, four vCPUs and 4 GiB, using one immutable 4096-task image. Medians
of per-round creation medians and of each joined/detached cleanup batch are:

| Host placement | Create p50 (µs) | Joined cleanup (s) | Detached cleanup (s) |
| --- | --- | --- | --- |
| Same LLC, four physical cores | 199.3 | 0.700 | 0.728 |
| Split LLC, four physical cores | 224.5 | 0.850 | 0.893 |
| Same LLC, two cores/four SMT threads | 199.9 | 0.730 | 0.788 |

Same-LLC placement helps this lifecycle/VM-heavy workload; these samples do not
justify changing general placement policy or claim SMT equivalence for CPU-bound
work. The twelve-vCPU capacity profile has higher creation cost than these
four-vCPU profiles; isolate broadcast kernel shootdowns and shared-VM traffic in
a dedicated experiment before assigning a causal explanation or tuning defaults.

`build/task-scale-churn/manifest.json` records six alternating joined/detached
4096-task rounds at four CPUs/4 GiB. All rounds return to identical process bytes,
global charges (1,658,752) and runtime mappings (421,888), with zero queued/held
cleanup. Managed backing stabilizes at 563 pages and extent metadata at 185 pages
by round four. Permanent direct-map splits stabilize at 838 pages. The final
16-page free-frame difference is primarily a 14-page cache increase; frame caches
are bounded at 32 pages/CPU and empty heap slabs at eight pages/CPU. Empty user
page-table ancestors remain until space exit; ordinary churn now reuses their VA.

This was 2026-10-17 qualification, not the N100's capacity or million-task
coverage. The full host/model, 1/4/16/32-CPU H1, four-CPU FIFO/H2, forced-backend
and production matrices passed; evidence includes
`build/task-stage6-qualification/manifest.json` and `build/task-stage6-final-host.log`.
Current limits, measurement requirements and remaining work are in
[task scalability](task-scalability-plan.md).

## IPC measurements

The 2026-10-15 AMD IPC matrix (`build/ipc-qualified-{1,4,16}`) retained nine warmed
VM samples per case. Reusable cache-resident rings reduced copies and amortized
notifications; setup/mapping/reclamation costs were separate. These are not DRAM
bandwidth or scheduler-independent latency figures, and their AUTO rule predates
the N100 policy.

| Guest CPUs | 4 KiB channel round trip | 4 KiB AUTO ring round trip | 4 KiB channel throughput | 4 KiB AUTO ring throughput |
| --- | ---: | ---: | ---: | ---: |
| 1 | 10.9 us | 7.9 us | 567 MiB/s | 639 MiB/s |
| 4 | 17.8 us | 16.5 us | 2238 MiB/s | 22646 MiB/s |
| 16 | 21.1 us | 19.8 us | 1663 MiB/s | 6482 MiB/s |

These are medians of nine warmed virtualized samples, not host CPU residency,
DRAM bandwidth or scheduler-independent transport latency. The reusable working
set is cache-resident; setup/mapping and cleanup costs are separate. Earlier
isolated four-CPU runs varied substantially (`build/ipc-throughput-4` and
`build/ipc-throughput-repeat-4`): channel bulk rates were 1546–2340 MiB/s and AUTO
rings 6383–23920 MiB/s.

Keep both rather than selecting the fastest run. The
one-CPU wait policy parks promptly; the SMP AUTO policy uses only qualified,
independently bounded MWAITX attempts before the shared futex slow path. WAITPKG was not
selected by that historical AUTO policy.
Scheduler policy, CET/KPTI, xstate preservation and production GPR rules remain intact.

The earlier checked-copy/REP tuning experiment reduced four-vCPU 4096-byte
round trips from about 25.6–25.9 us to 17.3–17.7 us. It combined checked-copy
and ring-copy changes, so it does not isolate either cost. One overlapping-VM
repeat was excluded. Evidence: `build/ipc-baseline-4`, `build/ipc-copy-4`,
`build/ipc-current-4`. Current semantics and reproduction are in [IPC](ipc.md).

## Whole-service N100 baseline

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

Measured on 2026-10-20. [Service benchmark](service-benchmark.md) retains the
workload definitions, counter boundaries and reproduction gates needed to
interpret these numbers. Longer sustained tails and memory/copy attribution
remain open; these results did not justify changing AUTO or adding handoff.

## Device protection and emulator qualification

D0–D6 reached bounded Intel VT-d/Q35 laboratory qualification on 2026-10-22.
Generic discovery, persistent ACPI and P1–P4 management followed; none qualifies
physical assignment. The initial Q35-only discovery/default-off settings and
discovery-only ACPI staging defaults have been removed from current guidance.
Current scope and protocols are in [device protection](device-protection.md).

### Deferred AMD-Vi fault evidence

AMD BIOS and OVMF runs passed queued completion and allowed bidirectional DMA,
then rejected the deliberately invalid event evidence. A **one-byte write from
requester `0x0200` to unmapped IOVA `0x4000`** returned:

```text
iommu: AMD-Vi event low=0x200a000000000000 high=0x0
iommu: fault source=0x0 expected=0x200 address=0x0 reason=2
```

The retained QEMU source explains both corrupt fields:

- `amdvi_page_walk()` calls `amdvi_page_fault()` with `as->devfn`, omitting the
  bus byte used for the actual device-table lookup.
- `amdvi_setevent_bits()` calculates its mask from the absolute bit offset.
  Encoding the address uses offset 64, causing `MAKE_64BIT_MASK(64, 64)` to shift
  a 64-bit value by 64 instead of using the offset within the selected word.
- The same fault path also unconditionally marks the event as an interrupt;
  event flag encoding, cached-permission fault reporting and overflow handling
  require review before D4's fault/storm gates can be trusted.

AMD's published IOMMU specification, revision 3.10, section 2.5.2/Table 57,
requires the device ID that caused the lookup and the faulting address. Copies
of that primary specification remain in `build/device-d1/amd-iommu-3.10.{pdf,txt}`.
The emulator's source is `qemu/hw/i386/amd_iommu.c` (event encoding near lines
322-357, page-walk fault near line 1933). Tunix must not substitute the expected
requester or address for corrupt event fields, nor treat a bus-zero-only test as
qualification of downstream requester attribution.

Raw evidence is under `build/device-d3/results`, with image/source hashes in
`build/device-d3/evidence.json`. Reproduction after building the opt-in image:

```sh
make -j2 disk disk-uefi check-gpr BUILD_DIR=build/device-d3 \
  ACPI_NAMESPACE=1 PCI_DISCOVERY=ecam PCI_RESOURCES=1 IOMMU_LAB=1 \
  SELF_TESTS=0 SCHED_DEBUG=0 BASH=0
python3 tools/iommu_test.py --vendor amd --disk build/device-d3/images/tunix.img \
  --output build/device-d3/results
python3 tools/iommu_test.py --vendor amd --uefi \
  --disk build/device-d3/images/tunix-uefi.img --output build/device-d3/results
```

The user deferred AMD-Vi completion to another system. These emulation issues
are independent of host CPU vendor. Preserve the failing source/address checks;
do not substitute expected values for corrupt hardware evidence. The current
reproducer is `make test-iommu IOMMU_TEST_VENDOR=amd` (also `test-iommu-uefi`).

### VT-d compatibility-interrupt correction and retirement fixtures

Vanilla QEMU v11.1.2 forwarded compatibility MSI even with GSTS.CFIS clear.
The tunix regression observed a real extra handler delivery after remapping,
then disabled bus masters and retained backing. Intel VT-d revision 4.0 §5.1.4
requires blocking when CFIS is clear or EIME is set. Fork commit `479c008406`
implements CFI/CFIS and the rejection; its QTest checks passthrough, toggling,
EIME, remapped delivery, requester mismatch, faults and reset. BIOS/OVMF isolation
and keyboard regressions passed. The failing behavior was not accepted as a
kernel fallback. Historical reproducer: `build/device-d4/results`.

The user replaced the vanilla-only requirement with maintenance of the published
`tunix_dev_patches` fork. Commit `aaa2cae1bc` adds host-only EDU delay and VT-d
queue-stall fixtures. D6 proved late-callback rejection, retained quarantine
charges and fail-stop handling of real invalidation timeout. Current commands and
required evidence stay in the active device document and the fork's README.

### Latest consolidated device validation before this cleanup

P4 validation on the N100: all 19 sequential jobs in
`build/device-general/validation/results.json` passed: full host suite; BIOS/OVMF
VT-d DMA, remapping, confined EDU service, late-DMA retirement, invalidation timeout
and overflow containment; BIOS/OVMF resource matrices; i440FX OVMF discovery; and
pinned service AUTO, required WAITPKG, and masked AUTO fallback. Two KVM vCPUs were
used throughout VM validation. Affinity reports verify vCPUs 1/2 and helpers 0/3
for the service profiles. WAITPKG had common-TSC/CPL3 qualification, 1,923 worker
hardware attempts, 206 dispatcher attempts and zero PAUSE fallbacks; masking
produced zero hardware attempts and real PAUSE/parking. These are functional
results, not performance comparisons. Final focused takeover host tests and
BIOS/OVMF VT-d runs also passed after the last bounds/constant-initialization checks.
Raw serial/QMP/fault-injection evidence remains in the individual target build
folders; orchestration logs and affinity evidence are in `build/device-general/validation/`.


### Deferred direct userspace interrupts

The 2026-10-20 discussion identified UINTR as a possible future notification
backend. It is outside D0-D8 and is not a prerequisite for device services.
The planned path remains a bounded kernel IRQ handler that records an event and
wakes the userspace driver when needed; no separate kernel worker is required
for every interrupt. Drivers can batch completions under the ordinary scheduler.

UINTR can deliver a handler within a running Ring 3 thread without kernel entry.
FRED independently changes kernel event entry/return and is not required for that
userspace path. See Intel's [UINTR architecture](https://cdrdv2-public.intel.com/868137/325462-089-sdm-vol-1-2abcd-3abcd-4.pdf)
and [FRED specification](https://cdrdv2-public.intel.com/780121/346446-flexible-return-and-event-delivery.pdf).

Connecting PCIe MSI/MSI-X to UINTR requires a qualified arrangement of I/O
interrupt routing/posting and user-interrupt state. This is not necessarily a new
chipset feature: [SPDK+](https://zhou-diyu.github.io/files/spdkp-hotstorage25.pdf)
demonstrates device-to-userspace delivery using existing hardware. Ordinary VT-d
posted-interrupt descriptors and UINTR descriptors have different layouts and
bookkeeping, so feature presence alone does not establish a usable integration.

A future design must preserve kernel-controlled routing, protected descriptor
state, notification rearming, migration/descheduling, pending-event ownership and
revocation. Prototype delivery is not proof of safe assignment to a compromised
driver. Keep the grant and DMA lifetime contracts independent of notification
delivery, and retain a kernel-mediated fallback. The N100 host directly reported
CPUID.7.0:EDX[5]=0 on 2026-10-20; no Panther Lake platform or direct device UINTR
path was qualified during this discussion.
