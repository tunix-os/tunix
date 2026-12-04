# N100 NIC throughput and CPU attribution

The following experiments used the [RTL8168H userspace driver](rtl8169.md). They trace how scheduler placement, clock reads and TCP buffering affected throughput. For the subsequent wired burst tests see [receive-path measurements](rtl8169-receive.md).

## Throughput and CPU observations

| 64-MiB HTTP transfer | Seconds |
| --- | ---: |
| Linux discard, same Ethernet/Wi-Fi peer path | 2.897196 |
| Tunix discard | 6.825805102 |
| Tunix ext2 output including fsync | 6.652168627 |

These single runs are functional throughput evidence, not NIC saturation
measurements: the host peer uses Wi-Fi, not a dedicated wired performance link.
Driver counters reported zero drops, without implying every hardware FIFO loss
was counted. File hashes were verified independently from Linux after clean
reboot. The post-reconnect 64-MiB discard transfer took 6.912788077 seconds.

A subsequent production build (N100_NIC_TEST=0) measured three sequential discard
runs per moderation setting, with `top -b` sampling once per second. Builds and
other VMs were stopped during measurement. Linux repeated the same wired-NIC to
Wi-Fi-peer download three times (2.885601, 2.700147, 2.770182 seconds).

| Setting | Median seconds | IRQ delta over three transfers | Reported drops |
| --- | ---: | ---: | ---: |
| Linux reference | 2.770182 | Not sampled | Not sampled |
| Tunix moderation 0 | 6.391592143 | 161096 | 0 |
| Tunix moderation 0x5151 | 6.130841815 | 145175 | 0 |

During intervals with an active HTTP client, average process CPU percentages
(100% = one CPU, excluding hard IRQ time) were network-srv 78.4%, rtl8169-drv
41.5%, httpget 8.6% at zero; and 89.8%, 39.7%, 9.3% respectively at 0x5151.
The faster setting does more work per second; these percentages are not CPU cost
per byte. The small Wi-Fi-backed comparison does not justify changing the
initial zero default. The raw knob remains available for dedicated wired tests.
Linux's mature stack/offloads remain substantially faster; further stack/NIC
batching and offload work is outside this first variant's qualification.

The tests-disabled root bundle and all 84 manifest entries were verified on disk;
the kernel log contained no error/panic records. Test downloads and measurement
scratch are removed after Linux readback; the latest production log and concise
passing qualification result remain. Linux remains the default boot entry;
Tunix is selected through the existing one-time GRUB entry.

## Worker placement comparison (2026-11-09)

This historical experiment compared fixed placement before ordinary service
pinning was removed. It put the Realtek worker on CPU 0 alongside socket owner 0,
then moved it to CPU 2 while socket owners stayed on 0/1. Its temporary
`NIC_WORKER_CPU_OFFSET` knob and N100-specific default have been removed.
Production NIC and network workers now retain scheduler-managed affinity;
only the explicit `NETWORK_BENCHMARK=1` fixture pins workers. These results
motivate reducing owner contention, not assigning a dedicated core per service.

A fresh same-peer comparison served the same 64-MiB payload from the 9950X
Wi-Fi address to the N100 wired NIC. Each build ran three sequential discard
transfers at each moderation setting, without concurrent builds or test VMs:

| Placement / moderation | Three elapsed times (seconds) | Median |
| --- | --- | ---: |
| CPU 0 / 0 | 6.8535, 6.2699, 6.7885 | 6.7885 |
| CPU 2 / 0 | 6.0291, 6.2642, 5.9387 | 6.0291 |
| CPU 0 / 0x5151 | 13.6091, 6.7665, 6.1858 | 6.7665 |
| CPU 2 / 0x5151 | 11.8561, 6.0873, 6.0496 | 6.0873 |

The default-moderation median improved about 11%. Both nonzero-moderation series
had a large first-run outlier; the samples do not support changing moderation
from zero. Wi-Fi variability and three samples limit the conclusion. The prior
Linux LAN median was 2.7702 seconds; it was not remeasured simultaneously.

During active default-moderation transfers, mean process CPU percentages were
network-srv 79.1%, rtl8169-drv 39.0%, httpget 8.6% on CPU-0 placement, versus
92.8%, 33.4%, 9.0% on CPU-2 placement (100% is one CPU; hard IRQ time excluded).
A nearly occupied network owner is the next profiling lead, rather than evidence
that NIC MMIO alone explains the remaining gap. These are utilization samples,
not per-packet CPU cost or proof of a single bottleneck. Reported driver drops
were zero throughout. Both clean reboots passed Linux readonly e2fsck, and neither
production kernel log contained error/panic records.

Required MWAITX, AUTO and masked service-execution regressions passed separately
on the 9950X. Required mode recorded 1,876 worker and 2,829 dispatcher hardware
attempts with zero PAUSE fallbacks; masked mode recorded no hardware attempts.
These functional tests do not qualify N100 hardware performance. Compact native
logs and CPU samples remain in `build/rtl8169/native-cpu{0,2}-20261109.json`.

### Scheduler-managed native follow-up

The subsequent production image removed fixed NIC and socket-owner affinity and
was installed with all 84 manifest entries verified and clean readonly e2fsck.
The N100 boot reported `scheduler-managed` for its NIC queue and both network
workers, established 1000-Mb/s full-duplex carrier and opened the USB shell.
A 1,198-byte LAN HTTP discard smoke test completed. This checks native operation,
not a new 64-MiB throughput result; the fixed-placement medians above remain
historical comparisons. Startup CPU samples do not prove later residence or
migration. Compact installation and visual-transcription evidence is under
`build/rtl8169/scheduler-{install,native}-20261109.*`.


## Scheduler-managed receive-path profile (2026-11-09)

With runtime kernel workers also scheduler-managed, three alternating 64-MiB
discard/file transfers measured discard **6.322/6.343/6.422 s** and buffered ext2
output **6.047/6.417/6.425 s**. Writes took 0.143–0.148 s and final fsync
0.0036–0.0040 s. Independent Linux readback verified every persisted byte and
readonly e2fsck passed. During 32 samples with an HTTP client present, `top`
reported mean network-srv **87.2%**, rtl8169-drv **48.9%**, httpget **9.6%**
(100% is one CPU; hard IRQ time excluded). The NIC reported zero drops.

Fresh Linux curl samples on the same N100 Ethernet/Wi-Fi-peer path were
**3.665/2.640/2.648 s**, median **2.648 s**. Runs were sequential, without
concurrent builds or benchmark VMs. Wi-Fi and the small sample count still
limit causal comparisons; QEMU's local NAT path is a separate experiment.

An opt-in [runtime owner profile](runtime-tuning.md#network-owner-profiling)
then covered three more alternating discard/file pairs:

| Measurement across six transfers | Result |
| --- | ---: |
| Owner turns | 1,221,321 |
| Monotonic clock calls | 4,308,720 |
| Elapsed time inside clock calls, summed across owners | 11.998 s |
| Control/cross-owner stage | 9.420 s |
| NIC transport stage | 8.853 s |
| Direct socket stage | 11.576 s |
| Maintenance stage | 8.520 s |
| NIC kick attempts / received hints | 500,015 / 350,921 |
| Delivered RX / completed TX frames | 284,073 / 380,904 |

Clock time is nested in the stages, not additional to them: about **31%** of
summed non-wait stage time. These are TSC elapsed intervals including
descheduling, not exclusive CPU costs; migration-crossing samples are discarded.
Instrumented discard samples were 6.626/6.539/6.452 s and file samples
6.267/6.295/7.295 s, so retain the disabled baseline separately. The profile
identifies repeated syscalls and notifications as material candidates; it does
not attribute the entire throughput gap to any single operation.

Source inspection also found byte-at-a-time ordered receive/copy/consume loops
and a window-update ACK on every application consume. The first optimization
batches ordered receive copies and bitmap updates, preserving the overlap/FIN
path, and avoids fragment-ID fence sampling when no allocated IDs need a new
retirement observation. The fast-clock and ACK/window policies are now implemented; their independent
measurements are recorded below. Copied NIC hints remain a follow-up candidate.
Compact native evidence is in `build/rtl8169/http64-*-20261109.json`.


### Next measured changes

The reusable [fast clock publication](fast-clock.md) now supplies libc reads
from the kernel's qualified TSC epoch and canonical per-CPU floors. Unsupported
sources retain syscalls. Protocol deadlines use this common interface rather
than a private network clock cache. Qualification and measurements are recorded
in the fast-clock guide.

[Directional shared NIC notifications](nic-notifications.md) now replace copied
hints by default, retaining control FDs, queue identity and retirement proofs.
Producer/consumer rechecks cover parking and configuration boundaries; shared
words grant no new DMA or device authority. The [TCP ACK policy](tcp-ack.md) separately reduces redundant acknowledgements
and standalone receive-window updates.
Linux's [tcp_cleanup_rbuf](https://github.com/torvalds/linux/blob/v6.18/net/ipv4/tcp.c)
checks whether reads significantly reopen the advertised window, while
[RFC 1122 section 4.2.3.3](https://www.rfc-editor.org/rfc/rfc1122.html#section-4.2.3.3)
describes receiver silly-window avoidance. Those are reference techniques, not
changes implemented by the initial bulk-copy optimization.


### Initial optimization results

The ordered-buffer/ID-fence changes measured discard
**6.018/6.068/6.028 s** (median **6.028 s**) and buffered ext2 output
**6.158/5.776/5.755 s** (median **5.776 s**), with profiling disabled.
These are about 5% and 10% below the earlier medians, respectively; the small
Wi-Fi-backed samples and the earlier baseline's `top` sampler limit attribution.
This remains substantially slower than Linux. No service or driver was pinned.

Three subsequent profiled pairs recorded 3,946,606 clock calls and 6.398 s
inside them, with 512,133 kick attempts and 353,867 received hints. Clock
intervals remain elapsed rather than CPU accounting. Instrumented discard
median was 6.149 s; file median was 6.055 s. Linux readback again verified the
64-MiB SHA-256 and readonly e2fsck passed; the fresh kernel log had no error or
panic records. `build/rtl8169/http64-bulk-20261109.json` retains the evidence.


Qualification for this change passed the host TCP connection/server/peer, UDP,
direct-socket, ID-history and owner-runtime tests; the ordinary userspace boot;
and all eight Intel/AMD × BIOS/UEFI × one/two-IOMMU NIC profiles. The live
management checks cover profiling authority and read-only counter rejection.
Real Linux and FreeBSD TCP peer tests also passed. Normal N100 boot was restored
with profiling disabled and a fresh USB-shell HTTP smoke test passed. No
physical cable or USB hotplug experiment was performed for this optimization.

### Fast-clock and ACK policy follow-up

[Fast clocks](fast-clock.md) reduced the native clock-read batch cost about 11x,
but did not produce a meaningful download gain. The [ACK/window policy](tcp-ack.md)
then reduced native TX completions by about 56% and IRQs by about 26%, while
64-MiB median downloads improved only about 1% (6.262 to 6.192 s discard;
6.382 to 6.298 s buffered ext2). Fresh Linux median was 2.709 s. QEMU benefited
more: about 2.0 s discard and 2.1 s buffered output.

File hashes/fsck and the
Intel/AMD NIC and real Linux/FreeBSD peer tests passed. The subsequent
[shared-notification comparison](nic-notifications.md#november-9-qualification-and-measurements)
reduced virtual medians to 1.908 s discard / 2.039 s file, versus copied
2.045/2.222 s. Native medians changed only slightly (6.175/6.067 to 5.967/5.983 s),
within observed Wi-Fi variation. Zero copied hints and coalesced wake counters
verified the selected path. The receive-credit investigation below addresses
a substantial part of the remaining native gap.

### Receive-credit and batching investigation (2026-11-09)

Native tests used the scheduler-managed Realtek driver, two network owners and
four N100 CPUs, with qualified clock-page flags=3 and raw/fast ordering checked
across all CPUs. The 64-MiB peer ran on the 9950X's Wi-Fi interface. Trials ran
sequentially without builds or VMs; they are LAN/path measurements, not NIC line
rate. Logs were uploaded live with `netcat`, then checked from Linux against
ext2 files after clean reboot. Kernel logs were selected by this boot's slot.

Increasing NIC posting ceilings from 8 RX/4 TX to 16/16 produced little change:
profiled discard medians were 6.041/5.918 s. Only 24 of 13,406 initial RX CQ
snapshots returned all eight credits. Raw Realtek moderation 0/0x5151 measured
5.893/5.924 s medians with profiling off; the small IRQ reduction did not improve
throughput. Neither setting changed the production default.

Linux sender `TCP_INFO` snapshots instead showed roughly 55% of sending-busy
time limited by the receive window. Linux on the N100 advertised roughly
0.7–1.4 MiB, while Tunix exposed only 32 KiB. These snapshots occur after file
enqueue, before every final byte is acknowledged; they are diagnostic counters,
not additive wall-time phases. NIC software/wire drop counters stayed zero.

That comparison selected up to 65535 bytes for new connections. Both settings
used the same 64-KiB embedded storage, avoiding an allocation-layout change
between trials. The current [receive policy](network-tcp.md#receive-credit-and-autosizing)
uses pooled backing and negotiated scaling, as measured below.

| Unprofiled 64-MiB operation | First paired boot | Final paired boot |
| --- | ---: | ---: |
| 32768-byte receive credit, discard median | 6.705 s | 5.732 s |
| 65535-byte receive credit, discard median | 4.367 s | 4.235 s |
| 65535-byte credit, ext2 output including fsync | 4.268 s | 4.305 s |
| Fresh Linux curl discard median | 2.763 s | 2.700 s |

Each discard median uses three alternating trials. The first 32-KiB set includes
16.110 s alongside 6.417/6.705 s; sender snapshots recorded 25 retransmissions
on that long trial. Its cause remains unqualified. The final header capture
covered all six confirmation transfers, file output and three Linux controls:
679,517 captured packets, zero capture drops, no zero-window intervals and no
ACK gap above 50 ms while data remained outstanding. The long tail did not recur;
this does not establish that it is fixed. Parsed summaries replace the raw capture.

Both 65535-byte files matched the expected hash from Linux and readonly fsck
passed. Writes accounted for about 144 ms and final fsync about 4.3 ms: file
output is not the dominant delay. Host TCP boundary/retirement tests, live
userspace, required/AUTO/masked service profiles, real Linux/FreeBSD peers and the
eight-profile Intel/AMD BIOS/UEFI single-/multi-engine NIC matrix passed.

Compact evidence: `build/rtl8169/nic4-summary-20261109.json`,
`nic4-{baseline,window,final}-readback-20261109.json`, the final installation
manifest proof and `build/nic4-matrix/summary.json`. No production service/driver
CPU pins were introduced. The following work replaces this unscaled receive
ceiling with pooled backing and RFC 7323 negotiation.


### Window scaling and pooled receive buffers (2026-11-09)

The [TCP receive policy](network-tcp.md#receive-credit-and-autosizing) now starts
at 65535 bytes and automatically grows funded receive storage up to 1 MiB.
It adapts FreeBSD's receive autosizing to owner-confined Tunix queues; a separate,
scheduler-managed helper prefaults pool chunks without allocating on packet owners.
Neither this helper nor the driver/service threads have explicit CPU pins.

A first implementation scanned out-of-order presence one byte at a time. Its
large-window CPU cost caused excessive retransmission and worse throughput.
Checked word loads, bitmap scans using baseline bit instructions, and copies of
whole absent spans removed that regression while retaining first-arrival data.

| N100 64-MiB operation | Elapsed seconds |
| --- | ---: |
| Fixed 65535-byte credit, optimized scan, two-trial median | 4.549 |
| Fixed 256-KiB target, two-trial median | 2.904 |
| Fixed 512-KiB target, two-trial median | 2.796 |
| Fixed 1-MiB target, two-trial median | 2.808 |
| Initial AUTO cohort, three-trial median | 2.849 |
| Final shipping-default AUTO, three-trial median | 2.643 |
| Final AUTO output to ext2, including fsync | 2.764 |

Final AUTO discard samples were 2.786/2.643/2.639 s. Fresh Linux controls before
this boot were 2.630/2.602/3.552 s (median 2.630 s); the longer sample is retained,
not excluded. After clean reboot, fresh Linux controls were 2.664/2.611/2.599 s
(median 2.611 s). These are sequential LAN measurements through the 9950X's Wi-Fi,
not a claim about line rate or identical scheduler/cache conditions.

The final file transfer spent 156 ms in writes and 2.8 ms in fsync. The batch
recorded zero NIC drops, zero advertised-zero-window episodes and no pool-budget
denials. After sockets closed, queued payload and borrowed pool backing returned
to zero; 2.21 MB of charged chunks remained cached. Network-service RSS increased
from 9252 to 10964 KiB over the batch. Charged chunk bytes include bitmap/metadata
but do not represent the service's complete allocator/RSS footprint.

Two-vCPU QEMU AUTO medians were 2.476 s with same-LLC host placement and 2.874 s
with split LLCs, versus reverse-direction Linux samples 1.790/1.816/1.887 s.
Captured SYNs offered WS=5; QEMU NAT's synthetic SYN-ACK omitted window scaling.
Those virtual sweeps therefore qualify the unscaled fallback, not large-window
growth. Linux/FreeBSD TAP peers and the native N100 qualify negotiated scaling.
Host vCPU affinity was verified before/after each VM; guest services stayed
scheduler managed. Tests and timed runs did not overlap builds or other VMs.

The position-dependent 64-MiB output survived clean reboot with SHA-256
`59ee865526882ff1fff08c21539f90f395e2a8c3971c4d96ac867c016f15248d`.
Linux verified all 85 installed OS entries and ext2 passed fsck before and after
removing temporary benchmark files. The current payload remains installed.

Host sanitizer/oracle tests, pool concurrency under TSan, real Linux/FreeBSD
peers, live userspace, required-MWAITX/AUTO/masked service execution and all eight
Intel/AMD BIOS/UEFI single-/multi-engine NIC profiles passed. Compact evidence is
in `build/rtl8169/tcp-{word,final}*`, `build/tcp-vm/summary.json`,
`build/tcp-receive-matrix/summary.json` and
`build/tcp-receive-regressions/summary.json`.
