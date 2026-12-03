# TCP adaptation

N5 implements a bounded FreeBSD-derived TCP end host behind native socket FDs.
Startup-fixed owner workers retain connection state independently of NIC selection; the
kernel enforces descriptor authority; [direct socket I/O](network-direct.md) adds
shared data dispatch alongside the copied path. Host state
and wire tests, live platform regressions, and Linux/FreeBSD interoperability
qualify this functional profile. Performance qualification is described in [network measurements](network-benchmark.md).

The [ACK/window policy](tcp-ack.md) provides bounded delayed ACKs, piggybacking
and substantial standalone window updates, with runtime controls.

## Input and output

`wire.hpp` adapts fixed-header admission and option decoding from the pinned
FreeBSD stable/15 `tcp_input.c`; see `third_party/freebsd-net/TCP-PORT.md`.
The IPv4 or [IPv6 owner](network-ipv6.md) must first validate IP addresses,
lengths and applicable checksums and complete reassembly. Family traits share
the same connection, listener, SYN-cache and offer machinery. TCP checks protocol, minimum header, data offset and the mandatory
pseudoheader checksum. Failure leaves the destination object unchanged. Input
is borrowed immutable private storage. During a NIC drain, consecutive segments
for one remote flow share an immutable packet pin and a queue entry. Segment ends
preserve wire boundaries. The receiving worker spends one scheduling credit per
segment and can resume the batch after a timer or another flow. A same-owner
established flow can use the NIC’s private snapshot directly after earlier local
handoffs have drained.

Options follow FreeBSD's parsing policy: MSS, window scale and SACK-permitted are
recognized only on SYN; SACK blocks only off SYN. Window scale clamps to 14.
Timestamps retain both values. Later recognized duplicates replace earlier ones.
Unknown framed options and wrong-sized known options are ignored; malformed
option framing stops the scan while retaining earlier recognized options. The
result marks that malformed tail for observation. This does not authorize any
connection-state change or negotiation by itself.

SACK edges, urgent pointer and reserved header bits remain untrusted decoded
metadata. The connection owner validates ACKs/SACKs against retained send
state and applies the supported negotiation policy. This layer does not claim
urgent-data, ECN, authentication or Fast Open support.

Output builds from typed header/options, validates before touching the destination,
and pads options to a four-byte header boundary. Buffers must not overlap. It
rejects out-of-phase negotiation options, excess option space and invalid SACK
ranges. TCP has no checksum-disabled value: a zero field is accepted only when
the complete checksum verifies. IPv4's maximum length bounds segments; route MTU
and the existing smaller owner profile impose additional limits above this layer.

## Sequence arithmetic

`sequence.hpp` uses explicit unsigned modular distances. Every live range must
span less than half the 32-bit sequence space; exactly half a cycle is unordered.
Closed intervals support ACK bounds, while half-open intervals support nonzero
receive windows. The connection owner handles zero-window probes.
SYN and FIN each consume one sequence number independently of payload length.
Neither wire decoding nor a sequence comparison can release retransmission data
without the connection owner's state and ownership checks.

## Connection ownership

One worker owns each connection for its entire lifetime. The port-sharded directory
publishes only nonrecycled IDs and tuple values. A receiving owner revalidates
those values after delivery through an SPSC lane. SYN tuple hashing distributes
children among startup-fixed logical owners; transactional remote accept transfers
the endpoint to the application without migrating its protocol state. Common
service endpoint IDs encode that ownership independently of kernel FD cookies
and NIC selection. UDP uses the same endpoint allocator.

TCP has its own transmit lane for each pair of owners. A fragmentable IPv4
datagram may retain its lane head throughout the fragment-ID recovery interval.
The separate TCP lane lets SYNs, data and ACKs make progress while that datagram
waits. Both classes use the same round-robin work budget and NIC queue credits.

For established remote IPv4 flows routed through an e1000e queue, a worker can
submit several full-sized data segments as one negotiated NIC request.
The advertised receive window, congestion window, path MTU and ordinary
per-turn segment budget still bound the submission. When the socket and NIC have different worker owners, a single immutable
packet pin carries the train over their existing TCP lane. The NIC owner
revalidates the route, neighbor and path MTU. Software fallback consumes the
queued prefix in order. The Internet owner records each wire segment for ICMP
quote validation. Retransmission, control packets and devices without negotiated
offload retain ordinary software segmentation.

Each deployed connection retains a 32-KiB embedded send ring and borrows receive
chunks from an owner-local pool. Receive credit starts at the configured initial window and grows under the
[receive autosizing policy](#receive-credit-and-autosizing); chunk alignment slack and presence bitmaps are charged separately.
Application write acceptance retains bytes in the send buffer. Wire submission
and NIC completion never release them: only a validated cumulative ACK does.
Ordered receive data uses bounded libc copies across chunk boundaries and bulk
bitmap updates; overlap/out-of-order data retains the first-arrival byte path. Copyout
and prefix consumption also use bounded ranges. Receive reassembly keeps
first-accepted bytes across overlaps and holds FIN until
preceding holes close. Application copyout is an offer; commit consumes its prefix,
while cancellation and MSG_PEEK preserve it.

SACK hints are restricted to transmitted, retained bytes above the cumulative ACK.
They guide retransmission without freeing data; RTO clears hints for receiver
reneging. The receiver reports up to four blocks (three with timestamps), most
recent first. Each direction negotiates its own receive scale from its frozen
growth ceiling; SYN windows remain unscaled. Peer omission disables scaling in
both directions. Timestamp PAWS precedes ACK/window
changes, expires after 24 days, and does not replace exact-sequence RST validation.
Missing timestamp options remain tolerated, matching the reference's input policy.

NewReno uses byte-counted growth, three-duplicate-ACK recovery and partial ACKs.
RTT sampling excludes retransmissions. RTO starts at one second, estimates SRTT
plus four variations, clamps to 200 ms–64 s and backs off on network timeout.
Local output backpressure cannot charge the same expiration repeatedly. Persist
probes retain bytes; keepalive is opt-in (two-hour idle, nine 75-second probes).
Handshake expiry is 75 seconds. TIME_WAIT lasts 60 seconds and restarts on an exact
repeated FIN. FIN_WAIT_2 has a 60-second timeout only after final socket release;
a live reader can continue after shutting down its write side. On final descriptor
release, unread payload (including out-of-order bytes) causes an abortive close.
An empty receive buffer returns its chunks immediately. The orphan retains the
sequence state needed to finish sending and acknowledge a peer FIN. New incoming
payload after final close triggers a reset because no reader can receive it.

## Listener and socket admission

Each owner allocates stable sockets and half-open entries on admission. A
tuple hash locates pending handshakes, and a deadline heap indexes their
retry and expiry timers. SYN-cache entries reserve their advertised initial
receive credit before emitting a SYN-ACK and transfer it to the full connection
on promotion. `listen()` clamps the requested backlog via
`net.core.somaxconn`, which defaults to 4,096. Half-open and completed
children have separate occupancy counts under that backlog, following the
[Linux admission model](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/tcp_input.c#L6749-L6766).
New SYNs are dropped when admission is full. Duplicate SYNs retain the
original ISS, options and expiry. A valid final ACK can promote the entry as
soon as accept capacity and child backing are available.

Accept reserves a completed child until checked address copyout and FD publication.
Cancellation returns it to the queue; successful commit binds its fresh kernel
cookie. Closing a listener destroys unaccepted children while accepted connections
retain independent tuple publications. Protocol retirement keeps orphan tuples
charged through closing/TIME_WAIT even after the kernel releases the FD record.

## Validation

`make test-network-tcp` covers wire/options and modular sequence arithmetic under
ASan/UBSan, with independent checksum oracles and protected guard pages. The same
wire test runs in native userspace boots.

`make test-network-tcp-connection` covers virtual-clock handshake/loss, output
backpressure, wraparound, overlap/reassembly, duplicate and partial ACKs, zero
windows, PAWS/scaling/SACK boundaries, reset validation, half-close/simultaneous
close, TIME_WAIT, keepalive and cache admission/expiry.

`make test-network-tcp-server` covers owner identity, listener lookup, transactional
accept/read cancellation, wrong-cookie refusal and accepted-child lifetime. Live
TCP fixture tests cover failed copyout and FD exhaustion during accept, blocked
accept during final FD close, partial writes, buffer backpressure, peek, EOF,
SIGPIPE, half-close, asynchronous refusal and transactional SO_ERROR.

The eight BIOS/UEFI × AMD-Vi/VT-d × one/two-IOMMU-engine profiles pass alongside
existing UDP/Internet/NIC lifetime tests. An independent wire peer drops SYN/data,
returns SACKs and reorders echoed data across sequence wrap. Real Linux and
FreeBSD peers validate complete streams on both NICs and after service restart.
The full host suite, native userspace, required-MWAITX/AUTO/masked service execution,
UEFI service launch and stream-service regressions pass on the 9950X. This is
functional KVM evidence, not physical NIC qualification or a throughput result.
Logs and peer identities remain under `build/nic-multi/`; the final matrix and
regression summaries are `build/network-n5-final-matrix.log` and
`build/network-n5-regressions.log`.

## Native socket subset

TCP uses the existing process-bound network context and descriptor rights.
`socket(AF_INET, SOCK_STREAM, 0/IPPROTO_TCP)`, bind, connect, listen, accept/accept4,
endpoint names, read/write/vector/message forms, shutdown and poll/select use the
copied broker and the N6 data adapter. Nonblocking connect starts once and reports EINPROGRESS; blocking
connect waits without the endpoint operation lock and queries that same attempt.
SO_ERROR clearing commits after copyout. Send/write raises SIGPIPE on EPIPE unless
MSG_NOSIGNAL suppresses it. Accepted FDs take only accept4's CLOEXEC/NONBLOCK flags.

SO_REUSEADDR, SO_KEEPALIVE and TCP_NODELAY are supported; accepted children inherit
protocol options. `SO_RCVBUF` selects a receive target and disables autosizing;
accepted children inherit explicit listener settings. Automatic getters report
the funded extent; explicit getters report the configured target. `SO_SNDBUF`
reports the fixed 32-KiB send capacity; its setter remains unsupported. Timeouts are kernel-local. Nagle is the default; TCP_NODELAY
flushes held small writes, and shutdown flushes a pending tail. OOB/urgent APIs,
MSG_WAITALL, MSG_TRUNC on streams, linger configuration, ECN, Fast Open, DSACK and
the full FreeBSD SACK pipe/loss estimator are not implemented. No rapid TIME_WAIT
recycling is attempted. Orphan zero-window retention is bounded to five minutes.

PMTU errors first match the Internet owner's transmitted-packet ledger, then the
connection's live sequence interval. Valid reductions lower segment size and
retransmit retained data; a quoted unsent/stale sequence cannot mutate a socket.
Established soft ICMP errors do not abort a synchronized connection. SYN_SENT
may fail with ECONNREFUSED after a matching port-unreachable error.

## Real OS peers

`make test-network-tcp-linux` runs the fixture with the current Linux kernel as
TCP peer on TAP links in a fresh user/network namespace. The test refuses existing
host interfaces and records the kernel release/build and kernel-notes SHA-256.
This is functional interoperability, not a pinned performance comparison.

`make test-network-tcp-freebsd` uses the checksum-pinned
[FreeBSD 15.0-RELEASE image](https://download.freebsd.org/releases/VM-IMAGES/15.0-RELEASE/amd64/Latest/).
The preparation tool checks both compressed and decompressed hashes. A disposable
cloud-init seed compiles `tools/network_echo_peer.c` inside FreeBSD; two private
socket-backed NICs connect the peer to the Tunix fixture. Both QEMUs belong to one
functional test. The image runs with a disposable snapshot; no host/physical NIC
is attached. Peer kernel identity, stream-validation records and commands remain
under BUILD_DIR. The FreeBSD peer release is distinct from the stable/15 source
commit pinned for the Tunix adaptation.

## Established connection lookup

The directory keeps port reservations/listeners separate from seeded four-tuple
lookup shards. Established traffic takes only its tuple shard's short metadata
lock. Bind/connect/child publication takes the port lock first, then the tuple
lock. Each binding allocates one stable record before taking either lock.
Intrusive indexes link the record by port and endpoint, and by listener or
seeded tuple hash. Exact tuple comparisons resolve hash collisions. Closing
a socket unlinks its record under the locks and releases the allocation
afterward. An allocation failure leaves the bind and routing views intact.
Connected endpoints cannot change their four-tuple in place.

A tuple miss drops its lock before taking the port lock, then rechecks the tuple
index in writer order before selecting a listener. This closes the race where a
newly published child could otherwise have its final ACK routed to the listener
and receive a spurious reset. Lookups still return copied advisory identities;
the receiving owner validates the endpoint and tuple before processing packets.
The seeded hash distributes load; it is not an authentication primitive or a
claim of cryptographic collision-flood resistance.

`test-network-tcp-directory` covers concurrent publication, lookup and
withdrawal, retarget and duplicate refusal, and child survival after listener
close. Its growth fixture admits 4,096 children sharing one listener and one
tuple shard under ASan/UBSan, then retires the listener and each child.

## Distributed listeners

A seeded full-tuple hash selects the SYN-cache/connection owner independently of
the listener owner. That owner keeps the connection after accept; accepting never
moves mutable TCP state. Flow owners allocate reference-counted listener
tickets on demand. A listener-local lock serializes admission and the
publication-order accept FIFO. Only the listener owner offers or commits the
head. Cancellation leaves it queued, and commit immediately releases the slot
even if the flow owner has yet to collect the cookie.

The physical RTL8168H has one receive queue. The current multiqueue
transport reports the queue on which a frame arrived, but negotiates no RSS
key, indirection table or stable steering generation. A SYN's arrival queue
therefore cannot independently select the SYN-cache owner: a retransmission
or final ACK can arrive elsewhere. Keep deterministic tuple steering until a
driver can publish a verified mapping, or publish a tuple-to-owner reservation
for the lifetime of the handshake. Reconfiguration must preserve that owner
through expansion. Outbound endpoint ownership is fixed at socket creation.

Successful accept commits the child's broker cookie before returning it. Its flow
owner adopts that cookie before checking listener closure, so closing a listener
immediately after accept cannot destroy the accepted child. Uncommitted tickets
observe closure and retire on their owner. The ledger outlives its publication
until every cache/child reference has gone. An epoch alerts owners with pending
handshakes to prune closed listeners. Established packet processing takes no
listener mutex.

Queued listener hints are revalidated against exact tuple and nonrecycled listener
origin after child publication. This prevents a late ACK from generating a reset
simply because expansion completed while that packet was queued. Established
packets still use the tuple shard directly.

`test-network-listener` exercises concurrent producers, 256-entry backlog
growth, independent admission counts, FIFO order, cancel/retry and
commit-before-close lifetime. The live fixture queues 80 loopback connections
before accepting any of them. The server
suite runs local and remote-owner accepts, including listener closure during SYN,
before accept and immediately after commit. Live worker counters distinguish
expanded connections from those expanded away from their listener owner.

## Receive credit and autosizing

The default is a 65535-byte initial target, autosizing enabled, a 32-MiB growth
ceiling and a 64-MiB service-wide receive-pool budget. Scale selection follows
the pinned FreeBSD `tcp_usrreq.c` loop and is frozen before the SYN. Initial raw
SYN credit is at most 65535 bytes; subsequent growth needs no renegotiation.
The desktop default follows current Linux's upper autotuning default. It limits
payload credit; Linux's tcp_rmem limit counts socket memory. The runtime upper
bound is the RFC 7323 wire maximum. The shared budget includes metadata and
limits actual growth across sockets. Large rings borrow their pointer index
from the same prefaulted pool. Small sockets keep the index inline.
Linux 6.18 initializes its RAM-dependent autotuning maximum to at most 32 MiB.
FreeBSD 15.0 sets its receive autosizing maximum to 8 MiB.
[Linux TCP initialization](https://github.com/torvalds/linux/blob/v6.18/net/ipv4/tcp.c)
and [FreeBSD TCP input](https://github.com/freebsd/freebsd-src/blob/releng/15.0/sys/netinet/tcp_input.c).
SYN-cache entries retain their original local policy, peer options and funded
initial credit through retries and promotion. Retransmitted handshakes cannot
supply RTT samples; successful unambiguous active/passive handshakes can.

Autosizing adapts FreeBSD `tcp_autorcvbuf`: an ordered stream using more than
3/8 of its funded extent over half a measured SRTT recommends 1.5x growth,
clamped to the handshake ceiling. Tunix additionally requires application read
progress during that interval. Unknown RTT, duplicate/reordered bytes and a
reader making no progress do not manufacture growth. Explicit `SO_RCVBUF`
disables automatic recommendations. Growth is admitted only after backing is
available; transient cache shortage retains existing credit and requests refill.

`SO_RCVBUF` accepts positive targets up to the permitted ceiling and clamps tiny
requests to 256 bytes. At handshake a small manual target also limits the
negotiated shift so that at least one quantum fits. Listener
settings are inherited at SYN admission. A setter cannot change an established
scale or exceed its ceiling. Lower targets take effect gradually: queued bytes,
out-of-order data, outstanding read offers and the highest previously advertised
right edge must all fit before backing is trimmed. Default-ceiling changes do not
invalidate previously admitted explicit listener targets.

Configured target, funded extent, queued bytes and advertised credit are distinct.
An explicit getter reports its clamped target even while growth or reclaim is
pending; an automatic getter reports its current funded extent. A peer omitting
window scaling retains the 65535-byte effective-credit limit, including when a
larger target was configured before negotiation. Existing kernel descriptor,
credential, capability and provider-incarnation checks remain authoritative.

Internal windows use byte counts. Only the wire encoder shifts to 16-bit units;
SYN/SYNACK fields are never shifted. Unlike the reference's upward rounding,
Tunix rounds down within funded credit and retains older promises across the
sub-quantum retraction allowed by [RFC 7323 section 2.4](https://www.rfc-editor.org/rfc/rfc7323.html#section-2.4).
FIN and sequence wrap retain the ordinary modular range rules.

## Pooled receive storage

Deployment uses private owner-local `PooledReceiveStorage`; small standalone
fixtures may use embedded storage. Each chunk contains 16 KiB of payload and a
presence bitmap. Growing rearranges a bounded pointer table without moving queued
payload. One extra chunk covers every consumed-prefix alignment, so consuming
application data cannot need an allocation to reopen existing credit. Word scans
skip empty/full bitmap ranges for reassembly, SACK, overlap and FIN retirement;
missing spans are copied in batches while preserving first-arrival bytes. Four
recently reported contiguous SACK ranges accelerate repeated ACKs. The bitmap
recovers older or newly adjacent ranges, including after sequence wrap. Window
autosizing counts newly contiguous bytes once when a gap closes.

One scheduler-managed refill worker per network service allocates, prefaults and
frees chunks outside packet owners. List-transfer mailboxes publish backing to
owner caches; no asynchronous message contains a connection pointer. Late refill
cannot target a retired socket. Owners normally cache 16 chunks, refill below
eight. The helper keeps a single batch in flight for each owner through collection.
An underfunded connection can adopt a partial batch, preserving a handshake
reserve and its full growth target. A contiguous FIN followed by the final read
returns the payload backing while retaining sequence history for duplicate FINs.
Surplus and budget pressure trim cached backing; active promised credit is retained.
The cache reserve adjusts downward with smaller budgets. Admission can refuse an
active open with ENOBUFS or drop a SYN until cached funding is available.

The pool budget charges requested chunk allocations, including bitmaps and chunk
metadata; it is not total process RSS and excludes allocator rounding, code,
send buffers and thread stacks. Lowering the budget does not cancel existing or
in-flight charges. New funding is denied until reclaim creates room. Copied and
direct read offers keep their existing copy/commit semantics; no mutable chunk
pointer crosses the service boundary or enters NIC DMA mappings.

Shutdown joins packet owners, clears connection/SYN reservations, closes pools,
then joins the refiller before collecting late publications and destroying pools.
No new service or driver CPU affinity is introduced.

## Runtime controls and observation

All controls belong to the selected provider incarnation and use the existing
management CONFIGURE authority; ordinary socket options retain socket authority.
Default changes affect future handshakes; existing scales/ceilings stay frozen.

| Control | Default | Meaning |
| --- | --- | --- |
| `net.tcp.recv_window` | 65535 | Initial target; fixed target when autosizing is off; 32768 through current maximum |
| `net.tcp.recv_window_max` | 33554432 | Future handshake ceiling, at least the initial target and at most 65535 × 16384 bytes |
| `net.tcp.recv_autotune` | 1 | Enable automatic growth for future sockets without explicit receive settings |
| `net.tcp.rx_pool_bytes` | RAM-derived | Shared chunk and retained cross-owner batch budget. The minimum covers owner reserves. |

The default budget follows [Linux's `tcp_mem` high-watermark formula](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/tcp.c)
using Tunix-managed physical pages. It is about 9.4% of RAM, with the Linux
192-page floor and enough backing for each owner's bootstrap reserve. This is
a byte allowance, with backing acquired on demand. The 16-chunk prefetch target
bounds spare refill work per owner. Changing the allowance does not change the
TCP window or allocate the configured number of bytes.

Read-only counters expose charged/cached/borrowed allocation bytes
(`rx_pool_charged`, `rx_pool_cached`, `rx_pool_borrowed`), queued payload bytes
(`recv_queued`), admitted growth and cache/funding denials (`recv_growth`,
`recv_growth_denied`), refiller byte-budget denials (`rx_budget_denied`), advertised zero
window episodes (`zero_windows`) and reclaimed chunks (`rx_pool_reclaimed`).
All names have the `net.tcp.` prefix. Borrowed backing includes SYN reservations
and alignment slack. A growth denial may mean a pending refill, not allocator OOM.

`rx_refill_work_ns` sums helper wall time, including preemption;
`rx_refill_max_delay_ns` reports the maximum observed request-to-helper queue delay.
Clock reads occur on refill/admission paths, not on steady-state data packets. Counters are
independent observations. Management briefly quiesces owners when inspecting
private state, keeping publication atomics off packet paths; inspect outside timed
intervals when benchmarking.

`make test-network-tcp-receive-pool` covers funding, injected allocation failure,
budget sharing, growth/trim with retained data, wire wrap, repeated ring rotation,
word-scan bounds, an independent byte oracle and concurrent refill/retirement under
ASan/UBSan. `test-network-tcp-receive-pool-tsan` checks mailbox concurrency.
`test-network-tcp-autotune` checks RTT intervals, reader progress and growth bounds;
connection/server tests add negotiation, minimum sizing, frozen SYN policy,
read-offer cancellation and active/passive autosizing. Native management/socket
tests exercise public options and read-only/configuration authority.
