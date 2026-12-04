# TCP adaptation

Tunix implements FreeBSD-derived TCP in `network-srv`. One logical worker owns a connection from handshake through retirement, independently of which NIC receives a packet or which CPU runs the worker. The kernel enforces socket descriptor rights. Eligible applications use [direct socket I/O](network-direct.md).

For delayed ACKs, piggybacking and window updates, see [ACK policy](tcp-ack.md). For throughput and placement results, see [network measurements](network-benchmark.md).

## Native socket subset

TCP uses the [process-bound network context](network-udp.md) and ordinary descriptor rights. Both the copied broker and [direct I/O](network-direct.md) implement stream I/O. Applications can bind, connect, listen, accept, query endpoint names, use read/write and vector/message forms, shut down, and poll/select. See [IPv6 sockets](network-ipv6.md#sockets-and-dispatch) for family and scope rules.

| Call or option | Application-visible behavior |
| --- | --- |
| Connect | A nonblocking connect starts once and returns `EINPROGRESS`. A blocking connect waits outside the endpoint lock and queries the same attempt. `SO_ERROR` clears only after copyout. |
| Accept | Children inherit protocol options, including explicit listener receive settings. A new FD takes only the CLOEXEC/NONBLOCK flags requested by `accept4`. |
| Write and shutdown | `EPIPE` raises `SIGPIPE` unless `MSG_NOSIGNAL` suppresses it. Nagle is the default. `TCP_NODELAY` flushes held small writes, and shutdown flushes a pending tail. |
| Socket options | Support `SO_REUSEADDR`, `SO_KEEPALIVE` and `TCP_NODELAY`. `SO_RCVBUF` selects a manual target and disables autosizing. A getter reports the explicit target or, in automatic mode, the funded extent. `SO_SNDBUF` reports 32 KiB and has no setter. Timeouts are kernel-local. |
| ICMP and PMTU | Match the quoted transmission and check the connection's live sequence interval. A valid reduction lowers segment size and retransmits retained data. Ignore stale or unsent sequence quotes. A matching port-unreachable can fail SYN_SENT with `ECONNREFUSED`. Established soft errors preserve the connection. |

Unsupported operations include urgent/OOB I/O, `MSG_WAITALL`, stream `MSG_TRUNC`, linger configuration, ECN, Fast Open, DSACK and the full FreeBSD SACK pipe/loss estimator. TIME_WAIT has no rapid recycling. Orphan zero-window retention is bounded to five minutes.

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

### Option decoding

| Wire input | Decoder behavior |
| --- | --- |
| MSS, window scale, SACK-permitted | Recognize only on SYN. Clamp window scale to 14. |
| SACK blocks | Recognize only off SYN. The owner checks edges against retained send state. |
| Timestamp | Retain both values. |
| Repeated recognized option | The later value wins. |
| Unknown option or known option with the wrong size | Ignore it if correctly framed. |
| Malformed tail | Stop scanning, keep earlier options and mark the tail for observation. |

The decoder reports metadata. The connection owner decides which negotiations and ACKs are valid. SACK edges, urgent pointers and reserved header bits remain untrusted. Urgent data, ECN, authentication and Fast Open are unsupported.

### Segment construction

Validate typed fields and options before writing to a nonoverlapping destination buffer. Pad options to four-byte alignment. Reject out-of-phase options, excess option space and invalid SACK ranges. TCP always verifies the full checksum, including when the checksum field is zero. The IP length limit, route MTU and owner profile bound output.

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
packet pin carries the train over their existing TCP lane.

The NIC owner
revalidates the route, neighbor and path MTU. Software fallback consumes the
queued prefix in order. The Internet owner records each wire segment for ICMP
quote validation. Retransmission, control packets and devices without negotiated
offload retain ordinary software segmentation.

### When bytes can be released

| Event | Effect on retained storage |
| --- | --- |
| Application write | Retain accepted bytes in the embedded 32-KiB send ring. Wire submission and NIC completion leave them there. Only a validated cumulative ACK releases them. |
| SACK or retransmission timeout | SACK hints apply only to retained, transmitted bytes above the cumulative ACK. They guide retransmission. An RTO clears the hints in case the peer discarded data. |
| Incoming data or FIN | Borrow chunks from the owner-local receive pool. Ordered bytes use bounded bulk copies and bitmap updates. Across overlaps, keep the first accepted bytes. Hold FIN until preceding gaps close. |
| Application read | Offer a prefix with bounded copies across chunks. Commit consumes it. Cancellation or `MSG_PEEK` preserves it. |
| Final FD close | Unread payload, even beyond a gap, causes abortive close. An empty receive buffer returns its chunks immediately. The orphan retains sequence state to finish sending and acknowledge FIN. Later incoming payload causes a reset. |

### Negotiation, recovery and timers

| Mechanism | Policy |
| --- | --- |
| SACK reports | Most recent first, up to four blocks (three with timestamps). |
| Window scaling | Each direction chooses its scale from its frozen growth ceiling. SYN windows are unscaled. Peer omission disables scaling in both directions. [Receive autosizing](#receive-credit-and-autosizing) |
| Timestamp PAWS | Check before ACK/window changes. Expire after 24 days. Tolerate missing timestamps and still validate RST by exact sequence. |
| NewReno | Byte-counted growth, recovery on three duplicate ACKs and partial ACK handling. Exclude retransmissions from RTT samples. |
| Retransmission timeout | Start at 1 s. Estimate smoothed RTT plus four variations, clamp to 200 ms–64 s and back off on network timeout. Local output pressure cannot charge an expiration twice. |
| Persist and keepalive | Persist probes retain bytes. Optional keepalive starts after two hours idle, with nine probes spaced 75 s apart. |
| Handshake and close timers | Handshake expiry is 75 s. TIME_WAIT lasts 60 s and restarts on an exact repeated FIN. FIN_WAIT_2 gets a 60-s timeout only after final FD release. A live reader can keep reading after write shutdown. |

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

## Listener and socket admission

Each owner allocates stable sockets and half-open entries on admission. A
tuple hash locates pending handshakes, and a deadline heap indexes their
retry and expiry timers. SYN-cache entries reserve their advertised initial
receive credit before emitting a SYN-ACK and transfer it to the full connection
on promotion. `listen()` clamps the requested backlog via
`net.core.somaxconn`, which defaults to 4,096.

Half-open and completed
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

## Distributed listeners

### From SYN to accepted descriptor

1. **Select an owner.** A seeded full-tuple hash picks the SYN-cache and connection owner independently of the listener. The connection stays there after acceptance. Outbound sockets get their owner at creation.
2. **Queue the child.** Flow owners allocate reference-counted listener tickets on demand. A listener-local lock protects backlog admission and the FIFO in which completed children are published. Only the listener owner may offer or commit its head.
3. **Publish the FD.** Cancellation leaves the child queued. On successful accept, commit the child's broker cookie before returning. That immediately releases the backlog slot, even while the flow owner has yet to collect the cookie.
4. **Handle listener close.** The flow owner adopts committed cookies before checking closure. Uncommitted tickets retire on their owner. An epoch alerts owners with pending handshakes. The ledger outlives its publication until the last cache/child reference retires.

### Why the arrival queue cannot select the TCP owner

The physical RTL8168H has one RX queue. Multiqueue transport reports the arrival queue but currently negotiates no RSS key, indirection table or stable steering generation. A retransmitted SYN or final ACK could arrive on a different queue. Tuple hashing keeps a handshake on one owner. Using hardware steering would require a verified mapping or a tuple-to-owner reservation that survives expansion and reconfiguration.

After child publication, revalidate queued listener hints against the exact tuple and nonrecycled listener origin. A late ACK can then reach an already expanded child without provoking a spurious reset. Established traffic goes directly through its tuple shard without the listener mutex.

`test-network-listener` exercises concurrent producers, 256-entry backlog
growth, independent admission counts, FIFO order, cancel/retry and
commit-before-close lifetime. The live fixture queues 80 loopback connections
before accepting any of them. The server
suite runs local and remote-owner accepts, including listener closure during SYN,
before accept and immediately after commit. Live worker counters distinguish
expanded connections from those expanded away from their listener owner.

## Receive credit and autosizing

### Receive window versus memory budget

| Quantity | Meaning |
| --- | --- |
| Initial target | 65,535 bytes by default. Reserve the initial credit before advertising it. |
| Handshake ceiling | Defaults to 32 MiB of payload credit. Freeze the policy and select the scale using the pinned FreeBSD `tcp_usrreq.c` loop before SYN. The raw SYN field cannot exceed 65,535. Later growth needs no renegotiation. |
| Funded extent | Payload that allocated receive chunks can hold. Large rings borrow their pointer index from the same prefaulted pool. Small rings keep it inline. |
| Queued bytes | Received bytes retained for the reader, including out-of-order data. They can occupy less than the funded extent. |
| Advertised credit | The byte allowance promised to the peer, represented in whole scale units. A peer that omits scaling caps effective credit at 65,535 bytes. |
| Shared pool budget | A RAM-derived byte allowance across sockets for chunks, metadata and related backing. Actual funding limits growth even below the handshake ceiling. See [runtime controls](#runtime-controls-and-observation). |

The receive target is measured in payload bytes. Linux's `tcp_rmem` accounts socket memory. The highest configurable wire ceiling follows RFC 7323.

Linux 6.18 initializes its RAM-dependent autotuning maximum to at most 32 MiB.
FreeBSD 15.0 sets its receive autosizing maximum to 8 MiB.
[Linux TCP initialization](https://github.com/torvalds/linux/blob/v6.18/net/ipv4/tcp.c)
and [FreeBSD TCP input](https://github.com/freebsd/freebsd-src/blob/releng/15.0/sys/netinet/tcp_input.c).

SYN-cache entries retain their original local policy, peer options and funded
initial credit through retries and promotion. Retransmitted handshakes cannot
supply RTT samples; successful unambiguous active/passive handshakes can.

### Growth and shrinking

1. **Measure demand.** Over half a measured smoothed RTT, an ordered stream must use more than 3/8 of its funded extent and the application must make read progress. Unknown RTT, duplicate or reordered bytes and a stalled reader cannot manufacture growth.
2. **Fund growth.** The FreeBSD-derived `tcp_autorcvbuf` calculation recommends 1.5× growth up to the handshake ceiling. Advertise it only after backing is available. A temporary shortage requests refill and preserves existing credit.
3. **Apply an explicit target.** `SO_RCVBUF` accepts a positive target within the permitted ceiling and clamps small requests to 256 bytes. It disables automatic growth. At handshake, the shift must allow at least one quantum. Children inherit the listener policy at SYN admission. Later default-ceiling changes preserve previously admitted explicit listener targets.
4. **Shrink when promises allow.** An established scale and ceiling stay fixed. Trim only when queued bytes, out-of-order data, outstanding offers and the highest advertised right edge all fit. The explicit getter reports the clamped target even while reclaim or funding is pending. The automatic getter reports the funded extent.

Descriptor, credential, capability and provider-incarnation checks still apply.

Internal windows use byte counts. Only the wire encoder shifts to 16-bit units;
SYN/SYNACK fields are never shifted. Unlike the reference's upward rounding,
Tunix rounds down within funded credit and retains older promises across the
sub-quantum retraction allowed by [RFC 7323 section 2.4](https://www.rfc-editor.org/rfc/rfc7323.html#section-2.4).
FIN and sequence wrap retain the ordinary modular range rules.

## Pooled receive storage

Deployed connections use private owner-local `PooledReceiveStorage`. Small standalone fixtures can use embedded storage. Each chunk holds 16 KiB of payload plus a presence bitmap. Growth rearranges pointers without moving queued bytes. One extra chunk covers consumed-prefix alignment, so reading data can reopen funded credit without allocating.

| Operation | Who owns the work? |
| --- | --- |
| Reassemble and acknowledge | The packet owner skips empty/full bitmap words and bulk-copies missing spans, preserving first arrivals. It caches four recent contiguous SACK ranges. Bitmap scans recover older or adjacent ranges across wrap. Closing a gap counts newly contiguous bytes once for autosizing. |
| Refill | One scheduler-managed service worker allocates, prefaults and frees chunks. It transfers lists to owner caches. Messages carry no connection pointer, so a late refill cannot target a retired socket. Owners normally cache 16 chunks and request refill below eight, with one batch in flight per owner. |
| Admit under pressure | A connection can take part of a batch while retaining its growth target and the handshake reserve. An unfunded active open can return `ENOBUFS`. A passive open may drop the SYN until funding arrives. |
| Reclaim | Trim surplus cached backing and reduce reserves when budgets shrink. Preserve already advertised credit. Contiguous FIN followed by the final read releases payload chunks and retains sequence history for duplicate FINs. |
| Shut down | Join packet owners, clear connection and SYN reservations, close pools and join the refiller. Collect late publications before destroying the pools. |

The budget charges requested chunks, including bitmaps and metadata. It excludes allocator rounding, code, send buffers and thread stacks. Reducing it preserves existing and in-flight charges and denies new funding until reclaim creates room. Copied and direct offers use the same commit rules. Mutable chunk pointers stay inside the service and outside NIC DMA mappings.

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

### Reading the counters

All names below have the `net.tcp.` prefix. Each counter is an independent observation. Inspect outside timed intervals because management briefly quiesces owners to sample private state.

| Counter | Interpretation |
| --- | --- |
| `rx_pool_charged`, `rx_pool_cached`, `rx_pool_borrowed` | Allocation bytes charged, in owner caches, or borrowed. Borrowed backing includes SYN reservations and alignment slack. |
| `recv_queued` | Queued payload bytes. |
| `recv_growth`, `recv_growth_denied` | Admitted growth and funding/cache denials. A denial can indicate a pending refill. |
| `rx_budget_denied`, `rx_pool_reclaimed` | Refiller byte-budget denials and reclaimed chunks. |
| `zero_windows` | Episodes in which the advertised receive window reached zero. |
| `rx_refill_work_ns`, `rx_refill_max_delay_ns` | Helper wall time including preemption, and maximum request-to-helper queue delay. Timing runs on refill/admission paths and leaves steady-state packets free of clock reads. |

### Pool qualification

`make test-network-tcp-receive-pool` covers funding, injected allocation failure,
budget sharing, growth/trim with retained data, wire wrap, repeated ring rotation,
word-scan bounds, an independent byte oracle and concurrent refill/retirement under
ASan/UBSan. `test-network-tcp-receive-pool-tsan` checks mailbox concurrency.
`test-network-tcp-autotune` checks RTT intervals, reader progress and growth bounds;
connection/server tests add negotiation, minimum sizing, frozen SYN policy,
read-offer cancellation and active/passive autosizing. Native management/socket
tests exercise public options and read-only/configuration authority.

## Validation

| Test | Coverage |
| --- | --- |
| `make test-network-tcp` | Host ASan/UBSan wire and sequence tests with independent checksums and protected guard pages. Native userspace boots repeat the wire test. |
| `make test-network-tcp-connection` | Virtual-clock handshake/loss and output pressure, sequence wrap, overlap and reassembly, ACKs, zero windows, PAWS, scaling, SACK, resets, half/simultaneous close, TIME_WAIT, keepalive and SYN-cache expiry/admission. |
| `make test-network-tcp-server` | Owner identity, listener lookup, transactional accept/read cancellation, wrong-cookie refusal and accepted-child lifetime. |
| Live TCP fixture | Failed accept copyout, FD exhaustion, close during blocked accept, partial writes, backpressure, peek, EOF, SIGPIPE, half-close, asynchronous refusal and transactional `SO_ERROR`. |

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
