# UDP sockets and network contexts

The N4 path provides kernel-owned Internet socket descriptions backed by the
signed `network-srv`. The service owns UDP state and packet processing; the kernel
owns descriptor rights, process selection, credential stamps, blocking and checked
copies. This is a bounded native/POSIX-oriented subset, not Linux binary compatibility.

[Direct socket I/O](network-direct.md) supplements this authoritative copied path
for eligible process-bound bindings; it preserves these datagram and FD contracts.

## Application API and authority

`tunix_network_context(scope)` selects an exact network provider through its
connection capability. All threads in a process share that selection. Entry
requires one actual kernel task, serializes with task creation and retires libc's
hidden reaper; it never stops application siblings. Fork and exec inherit the
weak provider incarnation. Controlled service launches start without a context.
Capability mode permits use of an existing selection but denies selecting another.
Only ordinary applications and init may select; a shared UID alone grants nothing.

Existing sockets retain their provider when the process selects another. Provider
exit, exec or role loss fails its descriptions and wakes waiters. Neither an old
socket nor a stale context reconnects to a replacement service. Context membership
holds no process pin. Live socket ownership and service role lifetime remain
separate from credential-based port checks.

The public libc path supports `socket(AF_INET/AF_INET6, SOCK_DGRAM, 0/IPPROTO_UDP)`, bind,
connect/disconnect, endpoint names, send/receive and message/vector forms,
read/write, shutdown, poll/select, dup, fork/exec and ordinary UNIX FD transfer.
Socket control, read, write, poll and transfer rights are checked independently;
SCM_RIGHTS preserves attenuation. CLOEXEC and nonblocking flags use ordinary
open-file-description rules. Unsupported families, protocols and ancillary data
are rejected explicitly; TCP stream contracts are documented separately in [TCP](network-tcp.md).

Reviewed SOL_SOCKET options are SO_TYPE, SO_ERROR, SO_REUSEADDR, SO_RCVBUF,
SO_SNDBUF, SO_RCVTIMEO and SO_SNDTIMEO. Timeouts are copied/validated in the kernel
and become one absolute deadline per blocking I/O call. Zero means no deadline;
nonblocking/MSG_DONTWAIT overrides waiting. A committed provider command is not
cancelled by an application signal: only unpublished readiness waits are
interruptible. Internal RPC has a separate five-second failure bound.

## Broker and offers

`include/tunix/network_socket.hpp` defines the copied internal envelope. Provider
commands require the signed network role. Requests stamp the exact incarnation,
nonrecycled endpoint cookie, request ID and effective UID. Applications cannot
supply those stamps, direct service pointers or numeric provider FDs.

The broker allocates one retained description per endpoint under a managed-RAM
byte budget. FD publication also follows `RLIMIT_NOFILE`. The signed provider
incarnation scopes both the cookie index and the remote endpoint index, so
readiness and replies can find the exact description. A wake pins the record
across notification. UDP owners also allocate protocol objects on admission.

Final close enqueues a prepaid release on the provider's FIFO without waiting
under FD locks. Exact acknowledgement or provider retirement reclaims the
record and returns its charge. Copied calls use records on their calling
kernel stacks and reuse the caller's wire buffer. Each provider dispatches
requests in FIFO order, alternating with final releases when both are ready.
An incarnation-qualified index validates exact replies. Provider loss detaches
outstanding requests and wakes their callers with unknown outcomes before
their stack records can retire. The broker allocates its provider record when a
signed network role binds and keeps its one-shot claim until role retirement.

A per-description operation lease serializes RPCs without holding descriptor,
file-position or topology locks. Blocking reads/writes drop that lease before
waiting. Replies and independent readiness updates carry an owner-monotonic
sequence, preventing an older EAGAIN reply from overwriting newer readiness.
Readiness is a level hint; callers must still handle races and EAGAIN.

CREATE is offered, FD publication is attempted, then ACK commits or cancellation
rolls back the unpublished endpoint. A receive offer reserves one queued datagram
until payload, source address and message-header copyout all succeed. Failed or
partial copies cancel without consuming it. Peek ACK preserves the datagram;
MSG_TRUNC can return its full original length. Empty datagrams consume records.
SO_ERROR uses the same acknowledgement discipline, with an error generation so
ACK of an earlier snapshot cannot clear a later error. Service-wide offer tokens never wrap or repeat across owners. The owner retains the last
terminal decision for idempotence; an opposite/stale decision cannot consume a
new reservation. Provider loss after submission has an unknown outcome and is
never automatically replayed.

## Protocol and owner model

`wire.hpp` adapts checked input from the pinned FreeBSD `udp_usrreq.c`, retaining
its notice. IPv4 UDP checksum zero is accepted; nonzero checksums include the
pseudoheader. Output always generates a checksum, encoding computed zero as
0xffff. Length must cover the eight-byte header and fit the received IPv4 payload;
trailing IP padding is trimmed. Destination port zero, truncated input, unreassembled
fragments and bad checksums fail before delivery. IPv4 reassembly precedes UDP. IPv6 uses the same endpoint/offer machinery with
family-specific addresses and mandatory checksums; see [IPv6](network-ipv6.md).

The port-sharded bind table places wildcard/concrete conflicts under the same
short metadata lock. No payload copy, allocation, IPC or callback holds that lock.
An owner serializes each endpoint's bind/connect/close. Ephemeral selection probes
49152–65535 from a CSPRNG seed. Binding below port 1024 requires the kernel-stamped
effective UID to be zero. Unknown local addresses fail rather than publishing a
fictional interface.

Duplicate bindings require reuse on both participants, selected before bind.
Unicast lookup prefers a connected peer, then a concrete local address, then the
newest endpoint ID; it delivers once, without fanout. The destination owner
rechecks identity and current peer after cross-owner delivery. ICMP errors are
correlated by the Internet owner's recent-output ledger and checked against the
current peer before publishing socket error state. A validated unmatched local
UDP port produces ECONNREFUSED; malformed/congested packets do not solicit errors.

Two socket workers own disjoint endpoint state; either can send through either
admitted NIC. Each producer has a separate SPSC lane to each destination owner.
Private N1 packet pins cross those lanes; mutable endpoint pointers do not. Each
NIC's Internet owner and transport remain single-threaded. Close/reconnect races
therefore invalidate value hints rather than leaving dangling socket pointers.

UDP supports payloads up to 65,507 bytes for IPv4 and 65,527 for IPv6, the
limits for ordinary datagrams without IPv4 options or IPv6 extension headers.
The copied broker uses its inline envelope for small datagrams and
request-sized backing for larger ones. Only the signed provider can fetch the
backing for an exact request. The provider hands the broker a borrow of the
offered packet pin. The broker copies it outside the lock into backing that
stays pinned if the request retires during the copy.
Large backing charges a managed-RAM budget separate from socket endpoint
metadata. The last copy or request reference returns the charge.
The ordinary receive ACK/cancel protocol still determines consumption.
A short receive can report the original length with `MSG_TRUNC`, including
when the copied prefix fits the direct lane.
UDP receive queues allocate record blocks with demand and charge packet backing
and record bytes, including for empty datagrams. The receive buffer defaults to
212,992 bytes. Reducing it preserves queued data and applies the new budget to
later arrivals. Owner packet allocators fund size classes independently of the
socket budget and reclaim backing after remote pins retire.
[Linux UDP queue accounting](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/udp.c#L1412-L1480)

Output acceptance means the service retained a complete datagram for transmission.
Queue and packet pressure can remove writable readiness. A retry submits the
entire datagram. IP fragmentation and protected NIC completion preserve ownership
after admission.

Read shutdown releases queued input after any outstanding offer resolves and
remains readable for EOF. Write shutdown removes writability. Shutdown joins all
producers, drains cross-owner pins, clears socket queues and verifies empty pools
before freeing their backing. Workers use private completion events and explicit
protocol deadlines; see [runtime wake rules](network-runtime.md).

## Configuration and limits

Init selects an explicit provider context for descendants and applies its
interface and DNS policy. The controlled multi-NIC fixture configures
10.0.11.1/24 and 10.0.12.1/24, plus local 127/8 delivery, with no default route.
See [normal deployment and configuration](network-configuration.md). Multicast/broadcast, UDP-Lite,
checksum offload, ancillary IP controls and receive error queues are not provided.
New UDP sockets sample `net.core.rmem_default` and `net.core.wmem_default`
(both 212,992 bytes by default). `SO_RCVBUF` and `SO_SNDBUF` clamp the hint
to the corresponding `net.core.{r,w}mem_max`, double it for accounting, and
report the effective size. Existing sockets keep their settings across
changes to the defaults or maxima.
[Linux socket buffer options](https://github.com/torvalds/linux/blob/v6.12/net/core/sock.c#L1230-L1285)

The send budget tracks packet backing until the UDP handoff releases its pin.
An indivisible datagram can cross the threshold. Subsequent sends wait for
credit while occupancy is at or above it. Once the link owner accepts a
datagram, its separate IP and NIC budgets govern transmission.

An uncertain transport or retirement failure stops this initial network provider,
so all descriptions in its context fail rather than pretending unaffected socket
outcomes are known. NIC grants/backing still follow the independent N2 protection
and retention rules. Dynamic interface recovery while the socket runtime remains
active is not implemented. Live address/route changes are supported independently
of driver replacement; existing descriptions never reconnect across provider loss.

## Validation

- `test-network-udp`: ASan/UBSan wire, binding, owner delivery and queue tests.
- `test-network-udp-tsan`: production foundation concurrency under ThreadSanitizer.
- `test-network-udp-server`: ASan/UBSan offer history, error generations,
  privileged ports, stale identities and capacity/readiness transitions.
- `test-userspace`: native foundation tests and existing process/namespace/IPC regressions.
- `test-nic-multi[-uefi]`: public libc and kernel broker with two owner workers by default,
  one/two delegated NICs, maximum-size IPv4 and IPv6 datagrams, independent
  wire checksums, bidirectional fragmentation and terminal-first reassembly,
  empty wire datagrams, loopback, fork/exec,
  CLOEXEC, rights transfer, timeouts, copy failures, quota recovery, FD-publication
  rollback and provider loss. `NIC_TEST_MULTI_UNIT=1` adds two IOMMU engines;
  run both Intel and AMD emulated IOMMU profiles sequentially.

The NIC peer is an isolated socket backend. It does not attach the guest to a host
network. Serial, launch, remapping and packet evidence remain under BUILD_DIR.
These tests do not qualify physical networking or establish performance numbers.

Broker admission alternates copied RPCs with prepaid final releases when both are
ready, with separate round-robin cursors. Sustained application calls therefore
cannot indefinitely strand released endpoint/owner capacity. Release storage is
reserved with the endpoint; retirement does not allocate a replacement command.
