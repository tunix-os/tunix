# Network stack evaluation and proposed integration

Implementation discussion, not an implemented interface. Initial requested
protocols: ARP, IPv4, TCP and UDP. Keep IPv6 packet processing, DHCP, DNS and
advanced routing outside the first working milestone. Numeric IPv6 libc APIs
already exist independently. Hostname resolution remains a later part of Stage 6.

## Evaluated sources

| Candidate | Useful properties | Tunix integration cost |
| --- | --- | --- |
| FreeBSD TCP/IP | Mature protocol behavior and BSD socket semantics; useful reference for lifecycle and errors | TCP input depends on mbufs, UMA, VNET, routing, socket buffers and kernel synchronization. A userspace import needs a substantial compatibility environment. |
| Linux TCP/IP | Extensive protocol and congestion-control work; useful behavioral reference | TCP input depends on Linux memory, socket, routing, RCU and other infrastructure. Importing it is a kernel-environment port, not linking a standalone library. |
| F-Stack | Demonstrates a FreeBSD-derived stack in userspace | Its DPDK and host integration are not Tunix's isolated nic-drv transport. Replacing those assumptions is a separate port. |
| lwIP | Standalone protocol core; raw callback API separates packet I/O from socket wrappers | Small platform adapter, explicit resource limits and timer integration. Raw API requires serialized ownership; it does not provide Tunix FD semantics or multicore flow scaling. |

Source inspection used [FreeBSD tcp_input.c](https://github.com/freebsd/freebsd-src/blob/main/sys/netinet/tcp_input.c),
[Linux tcp_input.c](https://github.com/torvalds/linux/blob/master/net/ipv4/tcp_input.c),
[F-Stack's architecture and setup](https://github.com/F-Stack/f-stack), and
[lwIP 2.2.1 TCP input](https://github.com/lwip-tcpip/lwip/blob/STABLE-2_2_1_RELEASE/src/core/tcp_in.c).
The [lwIP API description](https://github.com/lwip-tcpip/lwip/blob/STABLE-2_2_1_RELEASE/doc/doxygen/main_page.h)
explicitly describes callback ownership and distinguishes its raw API from raw
packet sockets. These are integration assessments, not performance measurements
or comprehensive security audits of the stacks.

## Recommendation for review

Use a pinned lwIP release as an internal engine in `network-srv`, initially with
a single event-loop owner and the callback API, not lwIP's socket shim. Evaluate
2.2.1 as the concrete candidate; review intervening fixes and license notices
before importing. Preserve upstream source and document Tunix-only configuration
and adapter code separately. Do not expose lwIP structures in the public ABI.

The event loop owns packet input, timer advancement and protocol callbacks.
Callbacks must not block on IPC, allocations without limits, or application
consumption. Separate queues feed the loop; bounded work per turn prevents
packet load from starving timers/control requests. A monotonic next-deadline
wait integrates with existing event/FD notifications. Hardware-assisted waits
remain qualified optional helpers, never a requirement for correctness.

This is initially one protocol CPU, not a promise of Linux/FreeBSD throughput.
Keep the adapter replaceable so future per-flow ownership/sharding or a different
engine does not change application ABI. Do not run multiple concurrent callers
into lwIP's raw API to obtain apparent parallelism. Measure before adding SIMD
checksum code or cache hints; existing libc copy dispatch is already reusable.

## Ownership and authority

- Kernel: socket descriptor identity, rights attenuation, readiness, process/
  namespace binding, provider lifetime and checked mediated operations.
- `nic-drv`: MMIO, DMA, IRQ and Ethernet transport under existing device grants.
- `network-srv`: ARP cache, IP configuration/routing, protocol state and socket
  buffers. It receives a private delegated NIC endpoint, not device authority.
- Libc: POSIX-facing socket calls and service dispatch; native descriptors remain
  authoritative across fork, exec, dup and SCM_RIGHTS.

Replace the NIC endpoint's current UID-0 client rule with explicit scoped
delegation to the controlled network role. Do not open raw packet access to all
apps or treat access to a network configuration handle as permission to grant
device access. Existing mount namespaces do not automatically become network
namespaces; initially use one controlled network domain and scoped client access.

Start with the existing copied NIC protocol. Bound outstanding requests and
receive backlog; evolve to batching/shared buffers only with explicit completion
and retirement contracts. Public socket handles cannot contain pointers into the
engine. Provider loss closes affected endpoints with defined errors; never replay
a send/connect whose outcome is unknown. TCP close, reset, half-close and pending
accept require distinct lifetime states. UDP preserves datagram boundaries and
reports truncation according to the selected API.

## Proposed milestones and acceptance gates

1. **Engine harness:** pin source, preserve notices, build with native libc, add
   bounded allocator/timer/random hooks and an opaque engine adapter. Replay ARP,
   IPv4, UDP and TCP under sanitizers, including malformed/truncated packets,
   loss, reordering, duplicate ACKs, retransmission and resource exhaustion.
   Seed protocol randomness from Tunix's CSPRNG; never substitute clock entropy.
2. **Controlled service:** add authenticated network role, private NIC delegation,
   bounded packet queues and static IPv4 configuration with loopback. Test peer
   isolation, stale handles, driver/service crash and restart. Supporting ICMP
   errors and MTU handling are protocol dependencies even without a ping utility.
3. **Socket broker:** define versioned native requests and kernel-owned socket
   descriptions; implement socket/bind/listen/accept/connect, send/receive,
   shutdown, names and the reviewed socket options. Specify blocking/nonblocking
   behavior, EINTR, deadlines, readiness, SO_ERROR, backlog and buffer limits before
   exposing each operation. Unsupported options fail explicitly.
4. **Libc dispatch:** add POSIX wrappers, read/write and vectored integration,
   poll/select, descriptor transfer and guarded shared-buffer acceleration.
   Retain copied fallback and the existing no-submitted-effects retry rule.
   Test fork/exec, CLONE_VM, adapter retirement and competing close operations.
5. **End-to-end qualification:** isolated QEMU peer tests for bidirectional TCP
   streams, UDP boundaries, ARP expiry, half-close/reset and delayed/lost packets.
   Run normal/UEFI boots, required/AUTO/masked service waits and production ext2
   roots. Record bounded memory/queue behavior under hostile traffic. Benchmark
   pinned same/split LLC placements separately from correctness tests.

Do not infer native N100 NIC support from QEMU e1000e results: its physical driver
and device isolation need separate qualification. No physical networking or
external network configuration changes are needed for initial validation.
