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
The IPv4 owner must first validate IP addresses/length/checksum and complete
reassembly. TCP checks protocol, minimum header, data offset and the mandatory
pseudoheader checksum. Failure leaves the destination object unchanged. Input
is borrowed immutable private storage; decoding never modifies it or owns its pin.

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

Each connection prepays 32 KiB send and receive windows plus bounded bitmaps.
Application write acceptance retains bytes in the send buffer. Wire submission
and NIC completion never release them: only a validated cumulative ACK does.
Ordered receive data uses up to two libc copies across ring wrap and bulk bitmap
updates; overlap/out-of-order data retains the first-arrival byte path. Copyout
and prefix consumption also use bounded ranges. Receive reassembly keeps
first-accepted bytes across overlaps and holds FIN until
preceding holes close. Application copyout is an offer; commit consumes its prefix,
while cancellation and MSG_PEEK preserve it.

SACK hints are restricted to transmitted, retained bytes above the cumulative ACK.
They guide retransmission without freeing data; RTO clears hints for receiver
reneging. The receiver reports up to four blocks (three with timestamps), most
recent first. Scaling is negotiated with local scale zero for the prepaid window;
peer windows use the peer's scale except on SYN. Timestamp PAWS precedes ACK/window
changes, expires after 24 days, and does not replace exact-sequence RST validation.
Missing timestamp options remain tolerated, matching the reference's input policy.

NewReno uses byte-counted growth, three-duplicate-ACK recovery and partial ACKs.
RTT sampling excludes retransmissions. RTO starts at one second, estimates SRTT
plus four variations, clamps to 200 ms–64 s and backs off on network timeout.
Local output backpressure cannot charge the same expiration repeatedly. Persist
probes retain bytes; keepalive is opt-in (two-hour idle, nine 75-second probes).
Handshake expiry is 75 seconds. TIME_WAIT lasts 60 seconds and restarts on an exact
repeated FIN. FIN_WAIT_2 has a 60-second timeout only after final socket release;
a live reader is not expired merely because it finished writing.

## Listener and socket admission

Each owner has 64 prepaid socket slots and 64 small SYN-cache entries. A listener
has a bounded backlog (1–32); half-open and completed children share that budget.
Full cache/backlog drops SYNs rather than allocating unbounded connection state.
Duplicate SYNs retain the original ISS/options/expiry. Only a checked final ACK
can expand a cache entry; failed preparation preserves the entry for retry.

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
protocol options. Buffer getters report the fixed 32 KiB capacities; setters are
not implemented. Timeouts are kernel-local. Nagle is the default; TCP_NODELAY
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
lock; removal withdraws the tuple before releasing the port reservation. Both
indexes start with 64 records per shard and grow in stable 64-record segments,
up to 1024 per shard. Allocation occurs before either metadata lock, followed
by locked capacity revalidation. Segments remain until service shutdown. This
removes the old 63-child single-listener limit; each owner still has 64 socket
slots and endpoint/process quotas remain independent. OOM, exhausted capacity
or an admission race returns ENOBUFS without partial publication. A full tuple
shard rejects publication without
changing the existing bind. Connected endpoints cannot change their four-tuple
in place.

A tuple miss drops its lock before taking the port lock, then rechecks the tuple
index in writer order before selecting a listener. This closes the race where a
newly published child could otherwise have its final ACK routed to the listener
and receive a spurious reset. Lookups still return copied advisory identities;
the receiving owner validates the endpoint and tuple before processing packets.
The seeded hash distributes load; it is not an authentication primitive or a
claim of cryptographic collision-flood resistance.

`test-network-tcp-directory` covers concurrent publication/lookup/withdrawal,
retarget/duplicate refusal, child survival after listener close, and tuple-shard
exhaustion rollback under ASan/UBSan, including concurrent 512-child admission
on one listener followed by listener withdrawal and individual child retirement.

## Distributed listeners

A seeded full-tuple hash selects the SYN-cache/connection owner independently of
the listener owner. That owner keeps the connection after accept; accepting never
moves mutable TCP state. A reference-counted listener ledger supplies at most 32
shared backlog tickets across all workers. Tickets stay charged through half-open
state, queued children and offered accepts. Only the listener owner selects and
commits/cancels offers; producers publish immutable child identity and addressing.

Successful accept commits the child's broker cookie before returning it. Its flow
owner adopts that cookie before checking listener closure, so closing a listener
immediately after accept cannot destroy the accepted child. Uncommitted tickets
observe closure and retire on their owner. The ledger outlives its publication
until every cache/child reference has gone. No listener mutex serializes packet
processing; atomic admission is confined to new connections and accept lifecycle.

Queued listener hints are revalidated against exact tuple and nonrecycled listener
origin after child publication. This prevents a late ACK from generating a reset
simply because expansion completed while that packet was queued. Established
packets still use the tuple shard directly.

`test-network-listener` exercises concurrent producers, bounded global backlog,
oldest-ready selection, cancel/retry and commit-after-close lifetime. The server
suite runs local and remote-owner accepts, including listener closure during SYN,
before accept and immediately after commit. Live worker counters distinguish
expanded connections from those expanded away from their listener owner.

## Receive-credit policy

`net.tcp.recv_window` selects receive credit for future connections (32768–65535
bytes; default 65535). Owners snapshot it at connection construction; changing it never shrinks
an existing peer's credit. Each prepaid receive ring now has 65536 bytes, with
an independently selected logical limit; out-of-order storage and advertised
right edges obey that limit. `SO_RCVBUF` reports the selected connection limit,
while `SO_SNDBUF` retains its independent send-buffer size. The extra prepaid
storage is about 36 KiB per connection slot, or 2.25 MiB per 64-slot socket owner.

The wire profile still offers a zero receive-window scale and caps credit at
65535 bytes, avoiding 16-bit wrap. The SYN cache advertises 32768 bytes; promotion
may expand it to the selected limit. Negotiating a larger receive scale and
buffer autotuning remain separate work. These limits do not change NIC/DMA
ownership, application mapping rights, or transactional receive consumption.
