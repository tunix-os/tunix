# Socket broker v1 contract

The shared records in `include/tunix/network_socket.hpp` use little-endian
fixed-width fields except Address's network-order byte arrays. N4 implements the
copied UDP path, kernel descriptions and POSIX-facing libc functions; see
`docs/network-udp.md`. TCP operations remain N5, and direct shared bindings N6.
The operation table records both implemented UDP and reserved TCP semantics.

## Identity, framing and admission

All operations use exact version and zero reserved fields. flags=0 in v1; operation
arguments carry the explicitly allowed behavior bits below. A private admitted
session binds service incarnation, client authority and quota. Request sequences
are nonzero, strictly increasing and nonwrapping within the session. Cookies echo
without granting authority. The broker derives endpoint and incarnation from a
pinned open-file description and verifies rights before publication. Endpoint=0 is
allowed only for CREATE. Fresh endpoint IDs are never reused in an incarnation.

Copied N4 messages use a fixed Message envelope, with an explicit payload length
inside its 8192-byte data area. The UDP payload limit is 8164 bytes. Credits bound
concurrent requests and retained descriptions; unused data bytes are not input. Shared adapters carry the
same logical payload via admitted buffer leases; offsets/lengths never come from
an unchecked virtual address. Unknown bits/options fail explicitly. Exact numeric
POSIX option/message constants are translated by the broker into the v1 fields;
foreign kernel structs are never copied as wire data.

Reserve queue, private state, payload and reply credit before acceptance. A request
can be rejected without effects before this point. Every accepted operation has
one terminal outcome; OFFERED is an intermediate reservation. Provider loss can
produce UNKNOWN and does not authorize replay. A request's deadline limits waiting,
not the lifetime of already accepted bytes or the right to reclaim its backing.

## Operation fields and commit points

Unlisted arguments are zero. Address payloads always use the 8-byte canonical form.

| Operation | Arguments/payload | Commit and result |
| --- | --- | --- |
| CREATE | arg0: 1=TCP stream, 2=UDP datagram; no payload | Reserve service socket, return OFFERED result=new endpoint ID/token. Publish kernel FD then ACK; cancellation before publication destroys the reservation. |
| BIND | Address | Atomically claim local tuple under scoped bind policy; COMPLETED only after publication. |
| CONNECT | Address; arg0 bit0=nonblocking | TCP initiates once; nonblocking result is EINPROGRESS after initiation and cannot use no-effect fallback. Final connection readiness/SO_ERROR is separate. UDP atomically selects peer. |
| LISTEN | arg0=backlog | Change socket state and effective bounded backlog atomically; no descriptor allocation. |
| ACCEPT | arg0 bit0=nonblocking | OFFERED result=child endpoint ID/token and peer Address. Reserve pending child while broker prepares FD. ACK consumes reservation; prepublication cancellation restores pending child or retires an unusable child with explicit error. |
| SEND | arg0 bit0=nonblocking, bit1=suppress SIGPIPE; arg1=0 connected, 1=explicit UDP Address prefix | TCP result is accepted byte count, possibly partial; UDP commits the whole datagram or fails without accepting bytes. Zero-length UDP still creates a datagram. |
| RECEIVE | arg0=requested capacity; arg1 bit0=nonblocking, bit1=peek, bit2=report full datagram length | OFFERED data/token: payload starts with the 16-byte Datagram metadata for UDP, followed by bytes. result gives returned logical byte count; ACK commits consumption except peek. Cancellation confirmed before copy success preserves queued input. |
| SHUTDOWN | arg0: 0=read, 1=write, 2=both | Owner commits direction state once; shutdown-write follows already accepted TCP data. |
| LOCAL_NAME / PEER_NAME | no payload | Snapshot Address without mutation; unconnected peer query fails. |
| GET_OPTION / SET_OPTION | arg0=option ID, arg1=0 | Reviewed typed option payload below; setters commit on owner, getters snapshot. |
| CANCEL | arg0=target request, arg1=target offer token or zero | Separate command result; never substitutes for the target result. ECANCELED only when target effects have not committed. |
| ACKNOWLEDGE | arg0=offered request, arg1=offer token | Exact offered result consumed once; duplicates cannot consume another result. |
| RELEASE | no payload | Broker's final open-file release detaches the endpoint; TCP protocol state can persist under quotas. |

Replies echo the request envelope endpoint (zero for CREATE, listener for ACCEPT);
new endpoint IDs are returned in result and remain within the same incarnation.
UDP Datagram metadata carries the original datagram size and a truncation bit;
other bits are zero. Payload byte limits include this prefix.
Offer tokens never repeat across owners in a service incarnation. Broker publication and ACK are not an atomic
cross-process operation: retain an idempotent ACK ledger until confirmed retirement.
A child FD already published remains authoritative even if its ACK response is lost;
never republish another FD. Read data successfully copied to the caller is returned
once even if ACK delivery fails; failed copyout preserves data only after confirmed
cancellation. Unknown outcomes retire the affected binding under existing dispatch
policy. Offers have bounded credits and lifetime; a timed-out offer cannot be
reassigned while an old client could still access its mappings.

## Options, readiness and errors

Initial option IDs: 1=socket error (GET only, signed 32-bit errno), 2=receive buffer
bytes, 3=send buffer bytes (unsigned 64-bit effective limit), 4=keepalive,
5=TCP_NODELAY, 6=reuse-address (unsigned 32-bit boolean), 7=receive timeout,
8=send timeout (unsigned 64-bit nanoseconds, zero means disabled). All values are
little-endian; validate exact size and range. Unsupported protocol/option pairs
fail ENOPROTOOPT. SO_ERROR's read-and-clear requires an offered value with ACK;
a failed copyout cannot silently clear it. N4 handles timeout options in the kernel
using an absolute per-call readiness deadline; it does not send IDs 7/8 to the UDP
owner. Keepalive/TCP_NODELAY are unavailable on UDP. Buffer setters cannot discard accepted
bytes to satisfy a lower limit; reject infeasible reductions.

Readiness is level state published through the kernel FD backend. Connecting TCP
becomes writable/error when its attempt finishes; EOF remains readable. Poll is
not a reservation, so concurrent consumers can still observe EAGAIN. Each process
receives SIGPIPE according to the broker's native send/write behavior; the service
must not send signals to a caller-supplied PID. Blocking waits can be interrupted:
return partial progress where applicable, cancel only uncommitted work, and never
claim EINTR means a transmitted operation did not occur.

## Implemented profile and deferred operations

These are internal logical records, not Linux ABI compatibility. TCP urgent data,
raw sockets, multicast APIs and arbitrary ancillary data are not in v1. sendmsg/
recvmsg initially support ordinary iovecs and address metadata only; descriptor
transfer remains an AF_UNIX operation. The eventual direct shared binding needs a
separate negotiated buffer-layout specification before N6, preserving these commit
points. N4 qualifies UDP operations against the actual broker and owners; N5 must
qualify the TCP rows. N4 CANCEL requires a nonzero exact offer token and does not
cancel accepted transmissions. Errors may complete with internal effects such as
auto-binding or clearing pending error state; they are not generic no-effect
fallback permission. SEND EAGAIN guarantees no datagram was accepted.
