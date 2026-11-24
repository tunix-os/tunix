# Socket broker v1 contract

The shared records in `include/tunix/network_socket.hpp` use little-endian
fixed-width fields except Address's network-order byte arrays. N4 implements the
copied UDP path, kernel descriptions and POSIX-facing libc functions; see
`docs/network-udp.md`. N5 adds copied TCP streams and transactional accept; see
`docs/network-tcp.md` for qualification status. Direct shared bindings remain N6.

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
| BIND | Address. On copied TCP binds only, arg1 can carry the exact low port attested by the kernel for this request. | Atomically claim local tuple under scoped bind policy; COMPLETED only after publication. |
| CONNECT | Address with zero arguments starts TCP/changes UDP peer. TCP-only arg0=1 with no payload queries an existing attempt. | TCP initiation returns EINPROGRESS and cannot use no-effect fallback. The kernel implements blocking/nonblocking policy through readiness; status queries never replay a SYN. Final SO_ERROR remains a separate offered read. |
| LISTEN | arg0=backlog | Change socket state and effective bounded backlog atomically; no descriptor allocation. |
| ACCEPT | arg0=fresh kernel child cookie; no payload | OFFERED result=child endpoint ID/token and peer Address. Reserve pending child while broker prepares FD. ACK consumes reservation; prepublication cancellation restores pending child or retires an unusable child with explicit error. |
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
5=TCP_NODELAY, 6=reuse-address (unsigned 32-bit booleans). IDs 7/8 remain reserved;
receive/send timeouts are kernel-local policy and are not sent to the service. All values are
little-endian; validate exact size and range. Unsupported protocol/option pairs
fail ENOPROTOOPT. SO_ERROR's read-and-clear requires an offered value with ACK;
a failed copyout cannot silently clear it. Timeouts use an absolute per-call
readiness deadline. Keepalive/TCP_NODELAY are unavailable on UDP. Buffer setters cannot discard accepted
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

## TCP retained-state profile

A TCP accepted child receives a fresh service endpoint ID before its kernel FD
cookie exists. ACCEPT carries that reserved kernel cookie; commit binds it and
makes the child callable. Service endpoint IDs share a nonwrapping allocator
across UDP/TCP and encode the startup-fixed logical owner layout (1/2/4/8/16
owners). The kernel cookie remains an independent authority stamp; a matching endpoint with a wrong cookie is rejected.

TCP receive reuses the 16-byte Datagram envelope for peer Address and byte count,
with flags=0 and original_length equal to the copied stream prefix. It does not
claim datagram boundaries. MSG_TRUNC and ancillary/OOB operations are rejected.
A stream send may accept a prefix; a zero result is valid only for an empty send.
TCP's prepaid send/receive buffers are 32 KiB and initially read-only options;
UDP retains its reviewed adjustable limits. SO_KEEPALIVE and TCP_NODELAY are
inherited by accepted children. New TCP connections use Nagle aggregation unless
TCP_NODELAY is set; retransmission and close-tail flushing bypass Nagle.

## Direct data attachment

N6 adds kernel-only `attach_direct` / `detach_direct` commands to the copied
provider envelope. They bind exact endpoint/cookie/incarnation identities to
kernel-created mappings; shared clients cannot submit these operations. The
provider's direct ledger admits only data and lease decisions and stamps its
private socket requests from that attachment. Request IDs use the high half of
the nonrecycled namespace; kernel RPC IDs remain in the low half.

See @ref md_docs_2network-direct "Direct socket I/O" for page layout, batches,
checked copies, timeout/no-replay policy and lifetime. Provider `unbind_provider`
permanently closes the incarnation after workers join and before their mapping
ledgers are freed. This does not select or authorize a replacement provider.

A receive lease permits SEND but temporarily refuses another RECEIVE with EAGAIN.
Other controls receive EBUSY with `rejected_no_effect`; the kernel waits for the
exact reply's state sequence to advance and retries only that proven-unaccepted
command. This internal refusal is distinct from an ordinary completed error and
must not become a generic replay policy. ACK/cancel bypass the lease gate.
