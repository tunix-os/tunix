# N100 wired receive-path measurements

The final 48 completed wired intervals transferred 12 GiB with zero MAC misses. Four concurrent flows delivered about 112 MiB/s. Two longer matrices encountered a refused probe connection; both affected passes were repeated. The sections below record the workloads, counter definitions and intermediate experiments behind that result. See the [driver contract and bring-up](rtl8169.md) for ownership and lifecycle.

## N100 wired Internet download (2026-11-19)

The N100 negotiated 1000 Mb/s full duplex. Debian redirected its 792,723,456-byte
amd64 netinst ISO to `saimei.ftp.acc.umu.se`. The full Tunix wget used IPv6 and
wrote to ext2 in 109.34 s end to end (7.25 decimal MB/s). Timing uses independent
wall-clock samples because zsh's external-command elapsed formatter returned an
invalid value. The following independent curl tests used IPv4, HTTP/1.1, the
same mirror address (194.71.11.138), and 64 MiB of response data discarded at
the client. Each request used a fresh connection. Rates include setup.

| Tunix receive policy | Seconds | MB/s |
| --- | ---: | ---: |
| Default AUTO, HTTPS | 10.37 | 6.47 |
| Default AUTO, HTTP | 10.14 | 6.62 |
| Fixed 256 KiB, HTTPS | 34.94 | 1.92 |
| Fixed 512 KiB, HTTPS | 18.21 | 3.69 |
| Fixed 1 MiB, HTTPS | 9.81 | 6.84 |
| Four simultaneous AUTO HTTPS ranges, 16 MiB each | 5.92 | 11.33 |

TCP connect took about 125 ms. At that RTT 1 MiB of receive credit permits at
most about 8.4 MB/s on one stream even before setup or stalls. Both the socket
receive storage and the runtime ceiling limit credit to 1 MiB. Raising only the
initial target through sysctl leaves that ceiling intact. The shared pool
reported zero budget denials over the Tunix trials.

The full wget consumed about 85 CPU-seconds in network-srv and 25 in rtl8169-drv.
The driver counted 566,318 delivered RX frames, 287,036 TX completions, 477,866
handled IRQ notifications and zero reported drops during the transfer. The IRQ
count covers both RX and TX. On the shorter, lower-latency LAN control, four
profiled downloads averaged 5.4 frames per RX batch and about 65,000 NIC wakes
in total. Setting raw interrupt moderation to 0x5151 yielded 3.74/3.69 s versus
3.66/3.56 s at zero. This setting did not improve the measured path.

The local server used the Ryzen's Wi-Fi, so these LAN controls isolate relative
costs. Across two trials, Tunix HTTPS to /dev/null took 3.72–3.80 s versus
4.44–4.46 s to ext2; HTTP to /dev/null took 3.54–3.64 s. Even the file-backed
HTTPS control exceeded 15 MB/s. These were buffered downloads without an
explicit fsync. The WAN receive-window sweep is independent of this LAN and
filesystem comparison.

On the same N100 Ethernet port, Linux wget chose IPv4 to the same mirror and
wrote the identical byte count to ext4 in 11.00 s (72.1 decimal MB/s end to
end). Linux reported a receive window near 22.27 MB during the transfer and a
minimum RTT of 124 ms. Its HTTPS and HTTP IPv4 64-MiB discard controls took
2.33 and 2.16 s respectively.

A separate Linux TLS client alternated between
restricted and default socket buffers on that same IPv4 path. With a requested
1-MiB receive buffer and window clamp it took 7.38/6.94 s; on defaults it took
2.35/2.33 s. The kernel adjusted the effective clamp to 1.39–1.48 MB in the
restricted trials. The contrast measures a real per-flow limit separately from
the OS choice, address family, filesystem and wget.

### Receive-window and notification follow-up

On the same wired N100, increasing the autotuning ceiling from 1 MiB to
32 MiB, removing a temporary ingress frame copy, and shortening direct-socket
publication and wakeups brought the complete ISO download to 83.07 s
(9.54 decimal MB/s including startup and redirect). Wget selected IPv6 and
wrote 792,723,456 bytes to ext2. The earlier Tunix measurement was 109.34 s.
The Linux result above used IPv4. Comparisons below pin the IPv4 mirror and
discard output to remove those differences.

| 64-MiB HTTPS range to /dev/null | Trial 1 | Trial 2 |
| --- | ---: | ---: |
| Tunix stock, 1-MiB ceiling | 10.52 s | 10.11 s |
| Tunix updated, 1-MiB ceiling | 10.52 s | 10.01 s |
| Tunix updated, 32-MiB ceiling | 8.39 s | 9.80 s |
| Linux default | 2.35 s | 2.33 s |

With the window held at 1 MiB, the old readiness syscall took 4.27 billion
elapsed TSC ticks across 139,267 publications. The endpoint-specific path
took 314 million across 147,013 publications in the same two-range workload.
These counters include scheduling delays. The updated 32-MiB trials still
made 1.72 million owner clock reads, handled 92,610 IRQ notifications and
delivered 93,438 frames. They averaged 2.9 frames per network RX batch. A
single fixed-window sweep (1/8/16/32 MiB) took 10.42/10.57/13.88/21.44 s.
Keep the small initial target and increase funded capacity as the socket drains.

During the full updated download, process accounting charged network-srv
18.65 user and 55.12 kernel CPU seconds, and rtl8169-drv 3.13 user and
17.46 kernel seconds. The NIC reported 398,254 handled IRQ notifications,
654,227 wait attempts, 567,723 received frames and zero drops. Eight local
64-MiB HTTP discard trials interleaved 8/16 posted credits and moderation
0/0x5151. All took 2.70–2.92 s. The driver spent 1.13–1.26 kernel CPU
seconds per trial and 0.22–0.23 seconds in userspace. Neither setting
justified changing the defaults. The Ryzen server's Wi-Fi limits this control.

### Wired N100 batch and loss measurements

The single-pair worker waits directly on the IRQ descriptor alongside the peer
notice. It drains productive passes up to a ring budget before checking control
input. Rearm acknowledges the observed work and rechecks the MAC's latched
W1C causes while masked. A shared-vector multi-pair device retains dispatcher
fanout. The `IRQ` statistic counts handled scan notifications, including software
rechecks. It cannot be interpreted as the number of physical MSI deliveries.

`nic-info --counters` asks the owning RTL8168H driver for a hardware tally dump
into its private DMA arena. Compare differences over one interval. MAC missed
frames precede descriptor delivery and cannot appear in the software drop
counter. In the paired 64-MiB HTTPS ranges, the 64-entry RX ring missed 622
frames in roughly 94,000. With 256 RX entries, an owner-lane wake hint and
batched TCP delivery, two ranges took 3.36 and 3.70 s.

The tally recorded no
misses and the TCP owners counted 275 segments arriving above the next expected
sequence, down from 19,523. Linux took 2.35 and 2.33 s on the same mirror.
The 256-entry ring covers three milliseconds at 1 Gbit/s for full-size frames.
TX still uses 64 entries. No service affinity is required.

Whole-image comparisons must specify the client, address family, output sink,
clock qualification and exact byte count. The wired N100 Linux control fetched
792,723,456 bytes with curl to discard in 9.39 s over IPv4 and 9.19 s over IPv6.
On Tunix, an IPv4 curl discard took 31.39 s while a following IPv6 wget to ext2
took 78.51 s.

Separate sequential ext2 buffered writes reached 100 MB/s at 4
KiB and 216 MB/s at 16 KiB. These results distinguish raw filesystem bandwidth
from the cost of interleaving socket and file operations. In a wired moderation
trial, one 0x5151 transfer ended early with a TLS EOF. The default remains zero.


### Whole-image reads and irregular file appends

Two unprofiled wget downloads of the 792,723,456-byte Debian netinst image to
the N100 ext2 partition took 53.86 and 53.55 seconds after owner/IRQ batching
and receive-pool refill changes. Both recorded zero MAC misses. In a separate
profiled run the TCP service made 396,575 direct read offers. After enabling
the [shared TCP receive window](network-direct.md), 663,614,603 bytes in one
download were consumed locally. The service made 46,472 direct offers and
used about seven CPU-seconds, compared with about 21 previously. Elapsed
times with and without profiling were 35.52 and 34.96 seconds.

The file sink had a separate cost. Wget issued 99,091 fully buffered writes,
averaging 8,000 bytes, and immediately flushed each. Measurement around its
actual stdio calls attributed 15.30 seconds to fwrite and 14.88 seconds to
fflush out of 36.53 seconds. This was a dirty EOF page being written back on
unaligned extension, independent of any application fsync.

Keeping an already
allocated EOF page resident reduced two full download times to 17.15 and
15.07 seconds. Both files matched the mirror's SHA-256. The tests used an
unmodified wget for timing; the stdio attribution used a separate instrumented
copy. Public WAN timing and interrupt loss can vary between connections.

The RTL8168H advertises symmetric Ethernet PAUSE during autonegotiation.
The native switch negotiated RX and TX PAUSE at 1 Gbit/s full duplex, as it
did with Linux. The carrier log reports the negotiated bits. PAUSE cannot
recover a frame lost between software owners, so compare the MAC missed-frame
count separately from `net.profile_tcp_handoff_drops`. The protocol owners
coalesce ACK output and returned TX credits once per destination within each
bounded NIC drain or cross-owner checkpoint.

For a same-filesystem control, Linux mounted the Tunix ext2 partition and
downloaded the full image with wget directly from the same mirror. Two IPv6
transfers took 9.44 and 9.37 seconds, and IPv4 took 10.20 seconds. Each matched
the mirror digest. Offline e2fsck passed before and after the control.

### Repeated full-image transfers

The final series used the N100's wired link, GNU wget, HTTPS and a new ext2
file for each 792,723,456-byte download. Elapsed time includes DNS, TLS and any
redirect. Hashing and removing the file happened outside the timed interval.
Every SHA-256 matched the mirror. Linux controls used the same physical machine
and ext2 partition.

| Download | Tunix elapsed (seconds) | Linux elapsed (seconds) |
| --- | --- | --- |
| Fixed mirror, wget IPv6 | 12.42, 13.00 | 9.44, 9.37 |
| Fixed mirror, wget IPv4 | 12.83, 16.74 | 10.20 |
| Original Debian URL, wget IPv6 | 14.44, 13.15 | — |
| Fixed mirror, curl IPv6 to /dev/null | 10.43 | 9.45, 9.28 |
| Fixed mirror, curl IPv4 to /dev/null | 10.41 | 9.79 |

Only the first wget run for each family enabled service profiling. Libc consumed
1.35 GB through the shared receive windows across those two runs, with 218
brokered reads. Self-duplication by wget's select implementation preserves the
socket's enrollment. Final socket close returned all borrowed TCP receive
chunks after every transfer. Earlier, competing downloads could exhaust the
shared budget while closed sockets awaited the peer FIN.

The two profiled runs recorded 6,375 cross-owner segment drops combined with
same-flow handoff batching, versus 23,676 in the preceding profiled pair.
WAN loss and queue placement vary. The full eight-transfer series still
recorded 34,864 MAC misses. Distinguish these from service handoff drops when
comparing future driver changes. The curl controls isolate the network/TLS
path from wget's file writes.

### Locating burst loss on the N100

Root can run `nic-info --rx-pressure on`, take before/after snapshots with
`nic-info --rx-pressure`, then disable sampling with `nic-info --rx-pressure off`.
Sampling starts disabled. Counters accumulate over one driver incarnation. The
worker samples descriptor ownership once per active RX scan, after admitting
posted buffers and before rearming descriptors. A completed head with no posted
buffer counts as queued without credit.

A completed last descriptor relative to
the current head means the entire in-order hardware ring is waiting. The full
ring samples are split by whether the worker has a posted buffer to use.
Repeated scans can observe the same burst. Use the hardware's 16-bit
`RX-missed` delta (modulo 65,536) to measure losses before descriptor delivery.

For service-side loss, enable `net.profile` and sample
`net.profile_tcp_drop_lane`, `net.profile_tcp_drop_pool` and
`net.profile_tcp_drop_size` around the transfer. These count TCP segments.
Credit exhaustion, descriptor ownership samples and TCP sequence gaps are
pressure indicators and must not be added to drop counts.

On November 20, 2026 the wired N100 fetched the same 792,723,456-byte image
from the fixed mirror ten times, with the diagnostic counters enabled. Curl
discarded the body in six runs. Wget wrote four ext2 files and all four
matched the mirror SHA-256. IPv6 used the credit order 8, 16, 16, 8 for each
workload. Two IPv4 curl controls used 8 and 16. Each row gives interval deltas.

| Sink | Family | RX credits | Seconds | MAC misses | Full scans without / with credit | TCP lane drops |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Discard | IPv6 | 8 | 9.92 | 0 | 0 / 0 | 0 |
| Discard | IPv6 | 16 | 9.88 | 10 | 21 / 1 | 2,342 |
| Discard | IPv6 | 16 | 9.62 | 0 | 0 / 0 | 0 |
| Discard | IPv6 | 8 | 10.25 | 1,441 | 2,026 / 4 | 1,712 |
| Discard | IPv4 | 8 | 10.65 | 11,902 | 17,477 / 60 | 0 |
| Discard | IPv4 | 16 | 10.29 | 1,356 | 1,908 / 1 | 2,879 |
| ext2 | IPv6 | 8 | 13.31 | 10,798 | 19,751 / 4 | 15,333 |
| ext2 | IPv6 | 16 | 13.68 | 16,924 | 28,741 / 9 | 4,571 |
| ext2 | IPv6 | 16 | 12.81 | 5,353 | 9,621 / 9 | 4,191 |
| ext2 | IPv6 | 8 | 21.99 | 13,682 | 962,796 / 3 | 3,537 |

All 34,565 software handoff drops occurred at destination queues. The packet
pool and oversized-segment counters stayed at zero. Almost every observation
of a full MAC ring coincided with exhausted posted credits. The samples do
not distinguish time spent in protocol callbacks from time an owner spent
descheduled. Public WAN bursts and flow placement varied between runs.
Doubling the posting ceiling still allowed losses at both stages.

The adaptive transport now snapshots a bounded batch from shared RX buffers
and returns credits before protocol dispatch. The table above predates this change.
Measure the tail of credit-return latency alongside MAC misses. For cross-owner
traffic, test retaining an already funded batch on a full destination lane and
retrying on returned space. Bound the backlog per source, preserve lane FIFO,
and exercise a second flow while one destination is stalled.

### Adaptive RX credits on the wired N100

The November 20 follow-up used the same 792,723,456-byte Debian image over
IPv6 HTTPS. The new build negotiated a 256-entry software RX lane on the
1-Gbit/s RTL8168H. Driver pressure sampling and service profiling were enabled
throughout the measured Tunix intervals. These trials paired the new driver and
service with an older on-disk libc, as established by the comparison below.
The disk test used wget and a new
ext2 file per transfer; all four hashes matched. Linux on the same machine
and partition took 9.41 and 10.04 seconds for wget and 9.24 and 9.72 seconds
for curl to `/dev/null`.

| New build and sink | RX policy | Runs | Median seconds | MAC misses per run | Total TCP handoff drops |
| --- | --- | ---: | ---: | --- | ---: |
| wget to ext2 | Fixed 16 | 2 | 30.75 | 0, 0 | 0 |
| wget to ext2 | Automatic | 2 | 30.69 | 0, 0 | 0 |
| curl to discard | Fixed 16 | 4 | 17.59 | 492, 138, 17,260, 0 | 2,365 |
| curl to discard | Automatic | 4 | 21.77 | 16,906, 9,821, 0, 7,261 | 3,421 |
| curl to discard | Fixed 256 | 2 | 17.84 | 17,084, 0 | 4,774 |

The older installed Tunix release took 106.51 and 120.98 seconds for two
verified wget files at fixed 16. It uses an older Realtek backend and lacks the
new pressure counters. That comparison covers the intervening stack changes as
a whole. The earlier development build in the preceding table also used fixed
16 and recorded 12.81 and 13.68 seconds; those runs were from a different
session. The within-build fixed/automatic trials isolate the posting policy.

The first boot alternated fixed 16 and automatic posting. One interrupted
discard sample was excluded and repeated. The second boot used the order
256, auto, 16, 16, auto, 256. All six second-boot connections reached
`2001:6b0:19::138` and received the first byte in 0.40–0.46 seconds.
Each setting had one loss-free transfer in 12.96–13.86 seconds and one
lossy transfer in 21.70–22.61 seconds. MAC misses are interval deltas of a
16-bit counter; the handoff count measures segments rejected at destination
lanes. No measured transfer recorded a packet-pool or oversized-segment drop.

Automatic posting funded 92 banks and trimmed 86 inside the four included
discard intervals, with zero funding refusals. The slow fixed-256 transfer had
no bank changes and observed a full hardware ring with no available software
credit on 76,234 scans. Repeated scans can represent the same burst. Automatic
growth works, but these measurements show no repeatable download speedup or
loss reduction. The full-ring scans identify credit starvation but do not measure
how long a driver waited for the next usable repost.

### Client libc and the TCP receive window

On the same N100 boot, the kernel, services, driver, client binaries and automatic
credit policy stayed fixed. The first four transfers used the previously installed
shared libc. The next four used the libc from the network service build. Both
clients fetched the same IPv6 HTTPS object; every file on ext2 matched its SHA-256.
Service profiling was on and the driver's optional RX pressure sampler was off.

| Client and sink | Previous libc (s) | Matching libc (s) |
| --- | --- | --- |
| wget to ext2 | 36.99, 36.59 | 12.42, 14.59 |
| curl to discard | 14.47, 22.21 | 10.58, 10.02 |

Both wget flows in each pair crossed logical owners. The old libc used about
397,000 direct read offers per file and received zero bytes through the shared
TCP window. The matching libc used 44,000–45,000 offers and received about
675 MB through the window. A partial hardware-root update can leave dynamically
linked ports on the older read path even when freshly built static clients work.
The native root bundle now ships and hashes its matching shared libc.

Cross-owner handoff still loses packets under bursts. With the matching libc,
both wget flows and one curl flow recorded 2,177–3,222 destination-lane drops
per transfer; the same-owner curl flow recorded none. The cross-owner curl
transfer still finished in 10.02 seconds. Placement and MAC misses are useful
for diagnosing individual bursts, but do not explain the old wget timings.

With both profilers off and the matching libc installed, the same boot ran the
four client/sink combinations in forward and reverse order. Elapsed time covers
the client through close; SHA-256 verification and removal were outside the
timed interval. These are buffered downloads without an explicit fsync.

| Sink | wget (s) | curl (s) |
| --- | --- | --- |
| ext2 | 10.99, 11.30 | 10.86, 9.97 |
| /dev/null | 10.52, 10.84 | 9.68, 10.07 |

The ext2 wget runs averaged 71 MB/s versus 82 MB/s for the earlier Linux
control. Switching wget to discard saved about half a second on average.
These public-mirror timings leave some run-to-run variation; they give little
reason to prioritize disk writeback for this workload.

### Why a TCP burst can still overflow the owner handoff

The adaptive credits govern the driver-to-service transfer. Inside the service,
`tcp_input_[source][destination]` is a separate SPSC queue with 32 batch slots.
A batch holds at most 16 segments or 8 KiB from one flow. For typical full-size
segments only five fit, and a flow change or end of a NIC drain can publish a
partially filled batch.

The source has already paid for an immutable packet pin
when a full queue rejects publication. The failed push preserves ownership, but
`publish_tcp` drops that pin and counts each discarded segment. The source also
shares a fixed 128-slot packet pool with other paths. Making only the queue
grow would move sustained pressure into the pool.

A scalable fix should keep the common send and receive paths allocation-free:

- Keep the embedded SPSC slots as initial capacity. On rising occupancy, fund
  additional batch slots and payload storage from an accounted service memory
  budget. Refill and trim outside the packet callback. Measure occupancy in
  bytes and batches; many short segments can exhaust metadata first.
- Retain an already funded batch on transient full and resume in FIFO order
  when the consumer returns space. Notify once on the blocked-to-runnable
  transition, with a recheck before parking. Keep retry work per destination
  and bounded per turn so one stalled consumer cannot block other lanes,
  TCP ACK output, timers or NIC reposts.
- Charge retained pins through consumption or retirement. Reconfiguration and
  shutdown must drain retained work as well as published slots before old
  route or pool state is retired. Record budget refusals separately from retries.
- Test a stalled consumer past 32 batches, a second active destination,
  allocator refusal and teardown with queued pins. For hardware qualification,
  compare high-water bytes, queue residence and driver credit-starvation
  durations alongside MAC misses, discarded segments and elapsed time.

#### Wired measurements before overflow queuing

On the wired N100, eight IPv6 curl transfers of the same 792,723,456-byte ISO
to discard alternated drain allowances in ABBA order twice. Both placements
occurred twice at each setting. Credits were automatic, service profiling was
on and driver pressure sampling was off. Placement below denotes the dominant
logical owner for the interval. All eight delivered the complete response.

| Cross-owner items per turn | Placement | Seconds | Destination-lane segment drops | MAC missed frames (16-bit deltas) |
| ---: | --- | --- | --- | --- |
| 96 | Same | 9.87, 10.22 | 0, 0 | 0, 0 |
| 384 | Same | 9.93, 9.85 | 0, 0 | 0, 0 |
| 96 | Cross | 10.60, 11.69 | 6,937, 1,758 | 10,042, 15,623 |
| 384 | Cross | 13.66, 10.78 | 2,500, 2,145 | 19,342, 24,915 |

Packet allocation and oversized-segment drops were zero throughout. Increasing
the drain allowance alone left losses at both stages and gave no repeatable
elapsed-time gain. The clock-based turn limit stayed at its default. These WAN
samples associate loss with worker placement; they do not establish which
worker was running during a particular burst or count sender retransmissions.

Four further default-budget transfers enabled the driver's pressure sampler.
The two cross-owner transfers illustrate the independent loss points:

| Seconds | Lane drops | MAC misses | Full-ring scans without / with posted credit |
| ---: | ---: | ---: | ---: |
| 9.80 | 1,338 | 0 | 0 / 0 |
| 14.16 | 1,257 | 28,352 | 172,251 / 2 |

The slower flow saw fewer lane drops. Repeated scans can observe one extended
stall, so add an opt-in duration histogram from first observed credit starvation
to first usable repost before tuning the driver. Keep the NIC owner able to
repost while another owner is congested. TCP gaps and SACK counts include later
segments arriving above a single hole, and also reordering; neither counts
retransmitted bytes. Use sender-side TCP counters on a controlled wired peer
for that measurement.

#### Retaining packets under backpressure

The TCP owner now retains overflow in a FIFO per destination, reusing funded
TCP chunks and the refill worker. Returned lane credit wakes a blocked source;
ordinary consumers still receive immutable pins. Route withdrawal and provider
retirement release unpublished batches. The initial lane still has 32 slots.

Enable the RTL8168H sampler with `nic-info --rx-pressure on` and read
`nic-info --rx-latency` before and after a workload. Each disjoint bucket counts
completed episodes from the first observed ready descriptor without credit to
the first successful receive into a posted buffer. Upper bounds are exclusive
at 8, 32, 128, 512, 2048, 8192 and 32768 microseconds. The last bucket includes
longer episodes. The maximum is in nanoseconds and covers the driver incarnation.
The interval includes descheduling between observations. Disabling sampling or
retiring the lane abandons an unfinished episode. Counters persist across toggles.

### N100 overflow and starvation timing

Eight 792,723,456-byte IPv6 HTTPS transfers to discard on the wired N100 used
automatic NIC credits, service profiling, driver pressure sampling and the
default cross-owner budget. Before this run the producer was changed to request
prefaulted chunks at half lane occupancy; the FIFO can continue growing while
that request is serviced. Each transfer returned the full expected byte count.

| Placement | Seconds | Retained / republished batches | Unfunded segments | MAC misses |
| --- | --- | --- | --- | --- |
| Same owner (four transfers) | 9.45–9.89 | 0 / 0 | 0 | 0 |
| Cross owner | 9.77 | 469 / 469 | 48 | 0 |
| Cross owner | 9.68 | 632 / 632 | 0 | 1,112 |
| Cross owner | 9.74 | 574 / 574 | 0 | 0 |
| Cross owner | 9.92 | 625 / 625 | 17 | 7,009 |

No segment was discarded solely because the destination lane was full. The
65 unfunded segments show that an asynchronous refill can still be outrun.
The previous reactive-only build saw 30 unfunded segments across two cross-owner
transfers. This sample does not establish an independent loss-rate benefit
from prefetching. In the two MAC-loss intervals the driver recorded individual
credit stalls of 16.88 ms and 199.00 ms respectively. The other six transfers
had no MAC misses. Timing alone does not distinguish a descheduled owner from
elapsed time waiting for remote credit, or count sender retransmitted bytes.

### Distinguishing a short RX bank from a stalled consumer

On the same physical N100 boot as the starvation histogram above, eight more
IPv6 HTTPS transfers to discard alternated automatic posting and fixed 256 in
ABBA order twice. Each policy saw two same-owner and two cross-owner flows;
each transfer received 792,723,456 bytes. Only two transfers added full-ring,
no-credit observations or MAC misses.

| RX policy, cross-owner flow | Seconds | Full-ring scans without credit | MAC missed counter delta (modulo 65,536) | Bank grows / trims |
| --- | ---: | ---: | ---: | ---: |
| Fixed 256, lossy | 18.88 | 307,040 | 18,438 | 0 / 0 |
| Automatic, lossy | 11.24 | 61,511 | 21,260 | 18 / 17 |
| Fixed 256, other | 9.69 | 0 | 0 | 0 / 0 |
| Automatic, other | 9.79 | 0 | 0 | 19 / 14 |

The fixed-256 lossy transfer produced one episode above 32.768 ms and raised
the driver's lifetime maximum from 199 ms to 2.699 s. The driver repeatedly
ran and found packet data ready while it lacked a destination. The long tail
can occur with the entire negotiated lane funded and no bank registration,
cancellation or retirement during the transfer. All four same-owner transfers
recorded zero MAC misses. The no-credit scan count measures loop iterations;
the 16-bit NIC counter can wrap more than once and is unsuitable for counting
TCP retransmissions.

A separate userspace observer sampled the driver's full-ring/no-credit count and
the service's published RX, turn and phase counters about every 30 ms at fixed
256. It read both services over their ordinary inspection interfaces; these
queries reach the dispatchers without submitting work to the socket owners.
The following are two contiguous periods with no new published RX frames.

| Sampled interval | Consecutive samples | Full-ring/no-credit scans | Completed service turns (both owners combined) |
| ---: | ---: | ---: | ---: |
| 8.632 s | 283 | 982,437 | 32 |
| 7.340 s | 240 | 833,370 | 28 |

At recovery, the largest accumulated phase delta in each trace was the combined
event wait. The first transfer took 37.01 s and recorded an 8.666 s driver
starvation episode. The second ended with an unexpected TLS EOF at 666,207,968
bytes; it is excluded from throughput comparisons. These phase counters sum
owners, include descheduling and publish on turn completion, so they cannot
identify the sleeping thread or an individual lost wake.

A third run submitted local work during a stall. After five or twelve consecutive
samples with full-ring pressure and zero RX progress, the observer opened and
closed four ordinary IPv4 UDP sockets without sending a datagram. This exercises
the broker-to-owner command wake path independently of Ethernet ingress. In all
five interventions the calls completed in 0.70–1.91 ms and the very next sample
showed 522–3,038 new RX frames. All eight IPv6 downloads completed. The observer
affects timing, so these runs diagnose liveness and should be kept separate from
throughput benchmarks.

#### Consumer stall diagnosis and regression test

The final pre-fix N100 trace showed all 256 RX completions pending while the
network owner had a nonzero arm ticket. The owner resumed at its protocol
timeout after 3.93 seconds. An older publication can advance the sequence,
then observe a newly armed consumer that already scanned that sequence but
has not entered the kernel. The directional event helper now coalesces only
after a wake matches a subscriber. The last completion can therefore wake
that consumer even if no further frames arrive. See [NIC shared
notifications](nic-notifications.md).

On the Ryzen host, the zero-match regression failed with the original helper. The
fixed helper passed the host ticket test and the two-process guest test. The
latter uses a read-only alias, an unchanged arm ticket and a single final
publication with no subsequent traffic. All eight virtual NIC configurations
passed RX/TX and restart. With the fix, three 64-MiB IPv6 HTTP transfers from
a local host peer to discard took 0.675, 0.759 and 0.677 seconds. A transfer
to ext2 took 0.788 seconds and the fixture verified persistent contents.

### Native post-fix timing

On December 3 the installed N100 used automatic RX credits, service profiling
and driver pressure sampling for sixteen complete IPv6 HTTPS downloads to
discard. Each returned 792,723,456 bytes. Debian had moved the original netinst
image to its archive. The serving peer changed from `2001:6b0:19::138` to
`2001:6b0:19::167`. The November eight-transfer prefunded series had a median
of 9.73 s and a range of 9.45–9.92 s.

| Dominant logical owner from counter deltas | Transfers | Median | Range | MAC missed counter delta |
| --- | ---: | ---: | ---: | ---: |
| Same as NIC | 8 | 9.91 s | 9.71–10.30 s | 25 |
| Across owners | 8 | 10.09 s | 9.89–10.27 s | 68 |

The driver recorded a maximum credit starvation episode of 3.88 ms. The service
recorded zero TCP segments dropped for lane capacity, pool funding or size.
The earlier multi-second starvation and incomplete TLS transfer did not recur
in this sample. Sender retransmissions were unobserved. A separate IPv6 wget
to ext2 completed in 12.03 s and matched the archived ISO SHA-256. The earlier
fixed-mirror wget times were 12.42 and 13.00 s.

On the same day, Linux 7.0.0-44-generic on the same N100 used r8169 and
firmware rtl8168h-2_0.0.2 on the 1-Gbit/s Ethernet port. Sixteen sequential
IPv6 curl downloads from the same archive peer to discard each returned
792,723,456 bytes. Across 8,907,203 received frames, both the ethtool hardware
rx_missed tally and sysfs rx_missed_errors stayed at zero in every transfer.

The separate sysfs rx_dropped counter rose by 147. Linux median elapsed time
was 9.15 s (9.04–9.54 s), versus 10.05 s over both Tunix series. Tunix reported
93 MAC misses in 8,914,599 received frames. These counters cannot assign the
throughput difference to those misses. Per-transfer Linux counter snapshots are
in `build/n100-perf-20261203/results/linux-wan.json`.

### Receive-credit experiment on the wake-fixed N100

The hardware RX ring holds 256 descriptors in both Tunix and Linux r8169.
In Tunix a second queue carries buffers posted by the network service. If a
frame is ready and this queue is empty, the driver leaves the frame in DMA
memory until it can deliver it. A long enough delay lets the MAC fill the
remaining descriptors. Linux's receive loop acquires packet backing during
NAPI processing and returns each processed descriptor to the device; a failed
allocation counts as a software drop. Compare both hardware and software
counters when evaluating alternatives. [Linux r8169 receive loop](https://github.com/torvalds/linux/blob/v7.0/drivers/net/ethernet/realtek/r8169_main.c#L4764-L4846)

The December 3 comparison changed only the RX credit setting during the
transfers. It alternated automatic posting and 256 prefunded slots in
two-download blocks on the installed Tunix build, with the same IPv6 archive
peer, discard sink and pressure instrumentation. Each transfer has its own
before/after snapshots, excluding policy transitions and log uploads. A
full-ring scan can observe the same burst repeatedly. Its count is distinct
from the MAC's missed-frame tally.

| Posted RX policy | Downloads | MAC RX frames | MAC misses | Full-ring scans without / with credit | Bank grows / trims during downloads | Median |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Automatic | 8 | 4,457,404 | 77 | 111 / 4 | 128 / 99 | 10.05 s |
| Prefunded 256 | 8 | 4,457,562 | 0 | 0 / 0 | 0 / 0 | 9.95 s |

Each policy saw four same-owner and four cross-owner transfers, all complete.
All 77 misses came in the first automatic transfer; it also saw 103 full-ring
scans without credit. Queued-frame scans without credit fell from 2,883 to
288 with prefunding. Neither policy recorded TCP owner-lane or pool drops.
The counters cannot establish which scan coincided with a particular lost frame.

The updated automatic policy counts useful frame arrivals across multiple drain
turns. It grows at half the current target and retains headroom at a quarter.
The observation and reclamation intervals are documented in [runtime tuning](runtime-tuning.md).

On the same N100 and mirror, eight further automatic downloads received
4,456,435 frames with **zero MAC misses**. The driver observed zero full-ring
scans without credit and one with credit. Queued-frame scans without credit
fell from 2,883 to 176. Bank grows/trims during downloads fell from 128/99 to
52/16. The TCP lane and pool drop counters stayed at zero. Median elapsed time
was 10.02 s.

Five transfers used the same logical owner and three used different
owners. Each pair started after seven seconds idle to exercise fresh growth.
These samples qualify burst absorption on this workload; the WAN timings offer
little evidence of a throughput change.
During the final eight-second idle interval the queue released nine additional
banks, bringing total measured grows and trims to 52 each.

### N100 receive-path CPU experiments

The December 3 follow-up used the adaptive-credit build, the same archive IPv6
peer and 792,723,456-byte ISO, and a discard sink. Each build ran six sequential
curl transfers in HTTPS, HTTP, HTTP, HTTPS, HTTPS, HTTP order. All twelve
returned HTTP 200 and the full byte count, with zero MAC misses. CPU times
include user and kernel execution charged to each process. The client timing
comes from the shell's child usage. Logical ownership comes from the service
counter deltas; thread placement remained scheduler managed.

#### IRQ rearm

A prototype kept a pending IRQ masked across nonblocking control
polls, then rearmed before a potentially blocking wait. UEFI/KVM multi-NIC
traffic and restart passed. Medians by TCP owner placement on the N100 were:

| Driver policy | Owner | Samples | IRQ notifications/frame | Driver CPU seconds/ISO | Elapsed seconds/ISO |
| --- | --- | ---: | ---: | ---: | ---: |
| Production | Same | 3 | 0.757 | 6.43 | 10.05 |
| Deferred rearm | Same | 2 | 0.737 | 6.62 | 9.74 |
| Production | Cross | 3 | 0.718 | 6.31 | 9.97 |
| Deferred rearm | Cross | 4 | 0.688 | 6.54 | 10.06 |

Deferral reduced handled notifications but supplied no consistent CPU or elapsed
time benefit. Production retains the original rearm policy. The IRQ statistic
includes software rechecks. A separate idle probe made 24 new TCP connections
per build to the local host after one-second gaps. Median connect / first HTTP
byte times were 2.18 / 5.72 ms for production and 1.97 / 5.57 ms for deferral.
The path includes host Wi-Fi, TCP and HTTP server time; it cannot resolve
interrupt-to-thread dispatch latency in isolation.

#### RX snapshot

The driver retains a writable alias of posted RX storage even
after publishing completion. Packet decoders depend on a stable snapshot from
header validation through checksum and dispatch. For a local cost comparison,
a native N100 test supplied immutable frames and alternated snapshot and direct
consumption in ABBA order. Both paths ran the Ethernet decoder and Internet
checksum over 1,048,576 frames, with a 256-slot input ring, 1,514-byte frames
and eight-frame batches. The four repetitions per path returned identical
digests. Median thread CPU time was 161.2 ms with snapshots and 100.4 ms
with direct access. That difference scales to about 32 ms at the observed
557,000 frames/ISO; this isolated test does not measure live cache sharing or
the effect of delaying repost. The production mapping still needs its snapshot.

#### HTTP versus HTTPS

On the production build, median CPU seconds per GiB were:

| Protocol and owner | Samples | Driver | Network service | curl |
| --- | ---: | ---: | ---: | ---: |
| HTTP, same | 1 | 8.71 | 9.40 | 2.89 |
| HTTPS, same | 2 | 8.73 | 9.68 | 3.64 |
| HTTP, cross | 2 | 8.31 | 13.96 | 2.28 |
| HTTPS, cross | 1 | 8.57 | 14.14 | 2.91 |

TLS increased client CPU consumption in both placements. The larger effect was
the network service's additional four to five CPU-seconds/GiB for cross-owner
flows. This comparison locates a cost in the ownership path; isolating ingress
handoff, ACK return and wake frequency requires separate measurements.

Four more plain HTTP downloads on the restored driver sampled owner activity.
Per received TCP data segment, the three cross-owner runs had medians of 2.95
completed worker turns and 1.42 wait calls, versus 1.62 and 0.41 in the
same-owner run. No run deferred a TCP input batch for backlog. The first
follow-up to test is how often an ingress batch wakes the TCP owner and its
generated output wakes the NIC owner back. Wait calls can return immediately;
these counters alone do not establish the number of scheduler context switches.

#### Cross-owner wake costs

Eight sequential IPv6 HTTP downloads per candidate
used the same 792,723,456-byte ISO and peer as the turn measurements above.
Coalescing packet-pool retire notices with queue hints yielded 13.94 median
network-service CPU-seconds/GiB on three cross-owner transfers. Requesting a
credit hint only after a stream producer encountered a full lane removed 0.67
hints per data segment, but the median remained 13.74 on three transfers.

Inlining header-only TCP output as well reduced cross-owner packet-retirement
callbacks from 0.95 to 0.47 per data segment; four transfers used 13.56 median
CPU-seconds/GiB. The original three-transfer median was 13.62. These changes
did not justify the extra queue state and larger output records. The credit
experiment recorded 4,410 MAC misses in one same-owner transfer; the other
23 transfers across these three builds recorded zero. The sample does not
establish what caused that outlier.

Resampling the RX completion tail after decode within the existing turn budget
reduced ingress event publications to 0.62 per cross-owner data segment (three
transfers). Network-service CPU was 13.73 seconds/GiB and median transfer time
was 10.12 s, versus 13.62 and 9.89 s in the original runs. Five same-owner
transfers and the three cross-owner transfers had zero MAC misses. Production
keeps one CQ snapshot per turn.

IPv6 TCP now uses the local link owner's send path directly when older output
has drained, as IPv4 TCP already does. Loopback delivery and backpressured
output keep their ordered queue path. Four same-owner transfers measured
0.009 packet-retirement callbacks per received data segment, 9.73 network
CPU-seconds/GiB and 9.74 s median elapsed. Four cross-owner transfers measured
13.55 CPU-seconds/GiB and 10.15 s. All eight completed with zero MAC misses.
The measured benefit is the removal of local queue and packet-pool work; these
WAN runs do not establish an end-to-end speedup.

#### Wired placement comparison

Run `python3 tools/network_placement_peer.py
HOST_IPV4 TUNIX_IPV4` on the wired peer, then `bash network_placement_trial.sh
http://HOST_IPV4:8778` on Tunix. The fixture compares cookie and queue-aware
placement in ABBA order. Each pass first downloads four 128 MiB streams sequentially, then runs four
in parallel, then four more alongside repeated 64-byte requests. Data comes
from RAM and goes to /dev/null.

Each probe includes creation of a fresh TCP
connection. Set `NETWORK_PROFILE=0` to measure the ordinary path; an optional
`CPU_SAMPLE` executable prints process CPU snapshots before and after each
workload. Build `tools/network_placement_cpu.c` with the Tunix SDK or native
compiler and set `CPU_SAMPLE` to its absolute path. The script restores both
sysctls on exit.

The N100 negotiated 1000 Mb/s full duplex to the LAN. The wired Ryzen Linux
peer served IPv4 HTTP from RAM. The final 72 workload intervals covered 18 GiB
of bulk payload with zero MAC misses. With profiling off, the medians below
use 16 single-flow intervals and four intervals per concurrent workload per
policy. Aggregate throughput uses total bulk bytes divided by the longest
curl transfer. Probe p95 is computed within each mixed interval.

| Workload | MiB/s cookie / queue-aware | Network CPU-s/GiB cookie / queue-aware |
| --- | ---: | ---: |
| One flow | 111.97 / 111.96 | 9.04 / 9.10 |
| Four flows | 112.10 / 112.14 | 10.17 / 10.46 |
| Four flows plus probes | 111.94 / 111.99 | 8.60 / 9.02 |

Mixed-load probe p95 was 15.90 / 16.31 ms. The profiled single-flow trials
had seven cross-owner and nine same-owner placements. All eight queue-aware
trials were same-owner. Classified by actual placement, cross-owner service CPU
was 12.71 CPU-s/GiB versus 9.86 for same-owner; driver plus service CPU was
20.17 versus 18.48. Cross-owner workers entered the event-wait syscall 0.58
times per received data segment and actually parked in 0.44 waits per segment.
Same-owner rates were 0.35 and 0.21. The profiled and ordinary runs have
different overhead and cookie distributions.

The cross-owner single-flow medians for calibrated thread-CPU samples were
0.10 µs per ingress batch publication, 0.89 µs per segment consumed, 0.57 µs
per worker notification and 3.91 µs per worker wait attempt. Publication is
near clock-pair measurement noise. The wait figure includes userspace polling
and kernel execution around the park. These nested scopes cannot be summed.
Queue-aware placement remains opt-in: it avoids a single-flow cost reliably,
while this workload showed no overall throughput or CPU win under contention.

#### TCP consumer batching and wait cost

Set `NETWORK_COMPARE=batch` for the
same ABBA test with cookie placement held fixed. Each TCP segment consumes one
cross-owner credit. A batch ends at the published packet boundary, the turn
budget or the next timer checkpoint. The worker then rotates to the next lane.
The production default is off.

With the original one-shot wait, 24 profiled wired intervals included single,
four-stream and mixed loads. Median first-scan readiness was 8%; 27% of brief
waits found a changed predicate on rescan. About 60% of kernel wait entries
actually parked. The calibrated brief-wait interval averaged 1.30 µs per wait
attempt at the median. Setup and unsubscribe/descriptor cleanup together
accounted for an estimated 4–6% of network-service CPU across workload/policy
medians. This estimate extrapolates sampled costs using the full syscall count.
Instrumentation can affect when a wait sees a change. Final VM unpins are
outside the kernel cleanup sample.

In the separate profiling-off comparison before optimizing the one-shot wait,
batch off/on gave 112.02/112.15 MiB/s for four flows. Network CPU was 9.66/10.47
CPU-s/GiB and mixed small-request p95 was 15.67/15.94 ms. Both pinned two-vCPU
QEMU runs validated all 65 samples, including mediated and shared TCP. A
profiling-off physical pass interrupted by a refused probe connection was
repeated in full and excluded from these figures.

With a local poll entry for one FD and immediate inspection of already-changed
words, four-flow teardown fell from 243 to 60 ns per sampled wait with batching
off. Setup stayed near 1.65 µs. The remaining measured setup and teardown
represented about 4.1% of network-service CPU in this case. Permanent key or
descriptor registrations would add lifetime and revocation work and could only
save part of setup. Revisit on hardware with a larger active wait set.

The final 48 completed intervals moved 12 GiB with zero MAC misses. With
profiling off, four flows delivered 112.13/112.15 MiB/s (batch off/on), using
10.05/9.95 network CPU-s/GiB. Mixed-load probe p95 was 15.36/15.72 ms.
The CPU ordering varied across comparisons, so batching remains experimental.
Two longer consecutive matrices encountered a refused probe connection, one
on each kernel. Both affected profiling-off passes were repeated in full. The
cause of the connection refusals remains open.
