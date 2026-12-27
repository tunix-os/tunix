# UDP sockets and network contexts

A UDP socket is a kernel open-file description backed by the signed `network-srv`. The kernel checks descriptor rights, credentials, blocking and user copies. The service owns the socket's datagrams and protocol state. Eligible processes use [direct socket I/O](network-direct.md) with the same FD and delivery semantics.

## Application API and authority

### Selecting a provider

| Event | Effect on the network context and open sockets |
| --- | --- |
| `tunix_network_context(scope)` | Select the exact provider reachable through the connection capability. Only ordinary applications and init may select. A matching UID alone grants no access. |
| Change context | All threads share the selection. Entry requires one actual kernel task and serializes with creation. Libc retires its hidden reaper. Application siblings must already have exited. Open sockets retain their original provider. |
| Fork or exec | Inherit the weak provider incarnation. Context membership does not pin the service process. Controlled service launches start with no selection. |
| Enter capability mode | Use the existing selection. Selecting another provider is denied. |
| Provider exits, execs or loses its role | Its descriptions fail and waiters wake. Stale contexts and sockets never reconnect to a replacement. |

### Socket operations

| Operation | Contract |
| --- | --- |
| Create and address | `socket(AF_INET/AF_INET6, SOCK_DGRAM, 0/IPPROTO_UDP)`, bind, connect, disconnect and endpoint name queries. See [TCP](network-tcp.md) for streams. |
| I/O and readiness | Send/receive, message and vector forms, read/write, shutdown and poll/select. Unsupported ancillary data, families and protocols fail explicitly. |
| Share a descriptor | Normal dup, fork/exec and UNIX FD transfer apply. Control, read, write, poll and transfer rights are independent. `SCM_RIGHTS` preserves attenuation. `FD_CLOEXEC` belongs to the descriptor and nonblocking status to the open description. |
| `SOL_SOCKET` options | `SO_TYPE`, `SO_ERROR`, `SO_REUSEADDR`, `SO_RCVBUF`, `SO_SNDBUF`, `SO_RCVTIMEO` and `SO_SNDTIMEO`. Buffer accounting is described below. |
| Blocking timeout | The kernel validates the timeout and derives one absolute deadline per I/O call. Zero means no deadline. Nonblocking or `MSG_DONTWAIT` skips waiting. A signal may interrupt an unpublished readiness wait. A committed provider command continues. Internal RPC has a separate five-second failure bound. |

## Broker and offers

`include/tunix/network_socket.hpp` defines the copied internal envelope. Provider
commands require the signed network role. Requests stamp the exact incarnation,
nonrecycled endpoint cookie, request ID and effective UID. Applications cannot
supply those stamps, direct service pointers or numeric provider FDs.

### Description lifetime

1. **Enroll.** Bind the signed provider once per role incarnation. Each endpoint gets a retained description charged against a managed-RAM budget. FD publication also observes `RLIMIT_NOFILE`. The socket owner allocates its protocol object on admission.
2. **Dispatch.** Index descriptions by provider incarnation, endpoint cookie and remote endpoint ID. Pin the record through a wake. A per-description lease serializes RPCs without holding FD, file-position or topology locks. Copied requests use the calling kernel stack and reuse the caller's wire buffer.
3. **Wait.** Drop the operation lease before blocking. Replies and readiness updates carry an owner-monotonic sequence so an old `EAGAIN` cannot overwrite newer readiness. Poll reports a level. A racing consumer can still get `EAGAIN`.
4. **Release.** Final close queues a prepaid release without waiting under FD locks. The broker alternates copied RPCs and releases when both are ready, with separate round-robin cursors and FIFO order within the provider. Exact acknowledgement or provider retirement returns the charge.
5. **Lose the provider.** Detach outstanding calls and wake callers with unknown outcomes before their stack records retire. Keep the provider's one-shot claim until role retirement. A submitted operation with an unknown outcome cannot be replayed automatically.

### What an offer commits

| Operation | What is reserved | Successful ACK | Failed copy or publication |
| --- | --- | --- | --- |
| CREATE | A new endpoint | Commit after publishing the FD. | Cancel the unpublished endpoint. |
| RECEIVE | One queued datagram, including an empty datagram | Consume only after payload, source address and message header copy out. A peek ACK keeps the data. `MSG_TRUNC` can return its original length. | Cancel after a failed or partial copy and leave the datagram queued. |
| `SO_ERROR` | One error generation | Clear the acknowledged generation. A later error survives. | Preserve the pending error. |

Service-wide offer tokens never wrap or repeat across owners. Each owner retains its last terminal decision for idempotence. A stale or opposite decision cannot consume a newer reservation.

## Protocol and owner model

`wire.hpp` adapts checked input from the pinned FreeBSD `udp_usrreq.c`, retaining
its notice. IPv4 UDP checksum zero is accepted; nonzero checksums include the
pseudoheader. Output always generates a checksum, encoding computed zero as
0xffff. Length must cover the eight-byte header and fit the received IPv4 payload;
trailing IP padding is trimmed. Destination port zero, truncated input, unreassembled
fragments and bad checksums fail before delivery. IPv4 reassembly precedes UDP. IPv6 uses the same endpoint/offer machinery with
family-specific addresses and mandatory checksums; see [IPv6](network-ipv6.md).

### Binding and delivery

| Decision | Owner rule |
| --- | --- |
| Reserve a port | Check wildcard/concrete conflicts under the same short port-shard lock. The endpoint owner serializes bind, connect and close. No copying, allocation, IPC or callback runs under that lock. |
| Select a local address and port | Refuse unknown local addresses. Probe ephemeral ports 49152–65535 from a CSPRNG seed. UDP bind below 1024 requires kernel-stamped effective UID 0. |
| Admit a duplicate | Both participants must select reuse before binding. |
| Deliver unicast | Prefer connected peer, then concrete local address, then newest endpoint ID. Deliver once. The destination owner rechecks identity and current peer on receipt. |
| Publish an error | Correlate ICMP against recent output and recheck the current peer. A validated unmatched local port produces `ECONNREFUSED`. Malformed or congested packets do not solicit errors. |

Each producer has a separate SPSC lane to each destination owner. Only immutable packet pins cross the lane. The two-worker fixture can send through either admitted NIC. Keeping endpoint state local means a late close or reconnect invalidates the identity hint while its packet remains safe to release.

### Datagram sizes and backing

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
after admission. During [IPv4 ID recovery](network-configuration.md#ipv4-id-history-and-recovery),
physical datagrams that need an ID can wait up to two minutes. Atomic DNS,
IPv6 and local datagrams have a separate queue and writable readiness.

| Shutdown event | Observable result |
| --- | --- |
| Read shutdown | Resolve any outstanding offer, release queued input and remain readable for EOF. |
| Write shutdown | Remove writable readiness. |
| Service shutdown | Join producers, drain cross-owner pins, clear socket queues and verify empty pools before freeing backing. Workers wait on private completion events and explicit [protocol deadlines](network-runtime.md). |

## Configuration and limits

Init selects an explicit provider context for descendants and applies its
interface and DNS policy. The controlled multi-NIC fixture configures
10.0.11.1/24 and 10.0.12.1/24, plus local 127/8 delivery, with no default route.
See [normal deployment and configuration](network-configuration.md). Multicast/broadcast, UDP-Lite,
checksum offload, ancillary IP controls and receive error queues are not provided.

| Buffer policy | Effect |
| --- | --- |
| Create | Sample `net.core.rmem_default` and `net.core.wmem_default` (both 212,992 bytes by default). Later changes to defaults or maxima preserve existing settings. |
| `SO_RCVBUF` / `SO_SNDBUF` | Clamp the hint to the corresponding `net.core.rmem_max` or `net.core.wmem_max`, double it for accounting and report the effective size. |
| Send credit | Charge packet backing until the UDP handoff releases its pin. One indivisible datagram can cross the threshold. Further sends wait while occupancy is at or above it. |
| After link-owner admission | IP and NIC queues use their own budgets and retain the packet through transmission. |

See [Linux socket buffer options](https://github.com/torvalds/linux/blob/v6.12/net/core/sock.c#L1230-L1285).

An uncertain transport or retirement failure stops this initial network provider,
so all descriptions in its context fail rather than pretending unaffected socket
outcomes are known. NIC grants/backing still follow the independent N2 protection
and retention rules. Dynamic interface recovery while the socket runtime remains
active is not implemented. Live address/route changes are supported independently
of driver replacement; existing descriptions never reconnect across provider loss.

## Validation

| Test target | Coverage |
| --- | --- |
| `test-network-udp` | ASan/UBSan wire, binding, owner delivery and queue tests. |
| `test-network-udp-tsan` | Production foundation concurrency under ThreadSanitizer. |
| `test-network-udp-server` | ASan/UBSan offer history, error generations, privileged ports, stale identities and capacity/readiness transitions. |
| `test-userspace` | Native foundation tests and existing process/namespace/IPC regressions. |
| `test-nic-multi[-uefi]` | Public libc and kernel broker with two owner workers by default, one/two delegated NICs, maximum-size IPv4 and IPv6 datagrams, independent wire checksums, bidirectional fragmentation and terminal-first reassembly, empty wire datagrams, loopback, fork/exec, CLOEXEC, rights transfer, timeouts, copy failures, quota recovery, FD-publication rollback and provider loss. `NIC_TEST_MULTI_UNIT=1` adds two IOMMU engines; run both Intel and AMD emulated IOMMU profiles sequentially. |

The NIC peer is an isolated socket backend. It does not attach the guest to a host
network. Serial, launch, remapping and packet evidence remain under BUILD_DIR.
These tests do not qualify physical networking or establish performance numbers.
