# Internet layer

N3 implements the private Internet owner under
`userspace/services/network/internet/`: Ethernet/ARP/IPv4, ICMP echo/errors,
fragmentation/reassembly, static multihomed routing and loopback. The opt-in
multi-NIC qualification runs these protocols through protected driver queues.
The [UDP socket layer](network-udp.md) connects application descriptors to
these owners; TCP is also implemented. Normal boot and administrative contracts are documented in
[network configuration](network-configuration.md).

## Ownership and routing

One thread owns an admitted interface's mutable neighbor, fragment, output and
PMTU state. It receives immutable private packet snapshots and an explicit
monotonic nanosecond clock. No callback may reenter an owner or retain a borrowed
packet view. Shutdown rejects new sends and clears protocol state; NIC leases
are retired separately, with backing retained on uncertain completion.

`RouteSnapshot` is an unpublished builder, sealed before sharing. A caller must
retain its lifetime while selecting a route. It carries no attachment authority.
Domain/interface/generation identities prevent state from crossing replacement
interfaces. Configuration rejects duplicate addresses within a domain.
IPv4 addresses on one attachment share an MTU. Addresses and routes use the
record capacity of the live configuration transaction. Automatic source selection
prefers the longest on-link prefix for the next hop, then the first configured
address in that prefix. Explicit bound sources must belong to the same attachment,
but may use another configured subnet on that link to reach a next hop. ARP
requests select an on-link sender; replies identify the exact queried address.
ICMP echo responses preserve the addressed local alias as their source. Resolve
local addresses with `local()` before physical `select()`; queue the result to
the selected owner rather than invoking another worker directly.

Physical selection uses longest prefix, then metric, then interface identity for
deterministic ties. Bound sources stay on their owning egress. Gateways must be
on-link; direct prefixes must stay within the configured subnet. /31 supports
point-to-point host addresses; /32 denotes a host prefix. Loopback uses 127/8 and
never ARPs or accesses a NIC. Physical ingress accepts only its own configured local addresses
(strong-host policy). Forwarding, dynamic routing and multicast are absent.

## Persistent policy inspection

`ifquery` validates and displays `/etc/network/interfaces`; it does not query or
change live interface state. `--interfaces FILE` selects another input, `--list`
prints names, `--auto` filters automatic interfaces, and `--json` emits structured
output. An optional interface name filters the result after the whole file has
passed validation. It is installed in recovery and fresh ext2 roots.

The current file subset supports `auto`, `iface NAME inet loopback`, and
`iface NAME inet static`, with repeated `address A.B.C.D/PREFIX` directives and
an optional on-link `gateway`. An explicit `netmask` can replace the CIDR prefix;
each address needs its own prefix. Order determines the primary address within
a subnet. DHCPv4 and separate IPv6 stanzas are also supported; see
[configuration](network-configuration.md) and [IPv6](network-ipv6.md). DNS policy
uses its own file; shell hooks and include directives are rejected.
The parser sizes file and stanza storage from the input and returns no partial
policy on error. See [network configuration](network-configuration.md) for normal boot
application and live management.

## Packet and neighbor contracts

Wire decoders use byte loads, preserve the result on failure and trim Ethernet
padding using the IPv4 total length. IPv4 numbers use network-significance order,
independently of CPU byte order. The segmented checksum carries an odd byte
across segments and folds bounded chunks. The AVX2 path sums bounded blocks of
at least 256 bytes without reading past the extent; small tails and builds without
AVX2 use the scalar reference. There is no hardware checksum offload. See
[network measurements](network-benchmark.md) for the local and whole-service results.

ARP validates Ethernet/IPv4 formats, operation and sender MAC against the frame.
Learning requires a solicited reply or a request addressed to this interface;
unsolicited replies cannot replace an entry. A zero source IP probe receives a
reply without learning. Local duplicates, off-link claims and foreign targets
are rejected. A neighbor gets up to three actual probe transmissions at
one-second intervals and a one-second failure hold-down. Reachable entries
expire after 60 seconds. Each link owner grows a hash index and deadline heap
from demand. Garbage collection uses Linux's soft and hard defaults of 512
and 1,024 entries and preserves records with queued work. The thresholds are
runtime tunables. [Linux ARP defaults](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/arp.c#L143-L175)

`send()` accepting a datagram means it has copied and retained it, not that it
reached the wire. No-route, oversize/DF, closed and capacity failures are explicit.
Fragmentable datagrams use disjoint owner partitions of the 16-bit IP ID space
(65,536 IDs with one owner, 4,096 with sixteen). After exhausting its partition,
reuse requires all local output and driver TX leases to drain,
then a two-minute hold-down. Time since allocation alone cannot permit reuse.
Atomic DF datagrams do not consume that budget. This conservative per-source
profile can backpressure non-DF traffic; per-destination ID spaces are not implemented.
Worker-owned history survives address changes and interface reconstruction. Cold boot
and provider restart require a proven egress fence plus a two-minute recovery interval;
see [configuration and recovery](network-configuration.md).
Pending packets allocate their actual bytes and expire after four seconds.
Each next hop has its own byte credit, with a 212,992-byte default matching the x86-64 Linux host. [Linux queue default calculation](https://github.com/torvalds/linux/blob/v6.12/include/net/sock.h#L2643-L2651)
The same credit controls the local path and packets awaiting frame capacity.
A full queue returns backpressure and preserves packets already admitted.
An expiry FIFO and per-peer ready rotation keep stalled peers off the regular
transmit scan. The IPv4 frame queue allocates blocks on demand, with Linux's
1,000-frame Ethernet default as a runtime admission limit per owner.
Fragmentation advances one committed frame at a time and retains its offset
across queue pressure. A train can span many owner turns even with a one-frame
queue. Pending expiry can abandon an unsent suffix. Already queued frames and
driver TX leases follow their normal completion path, including the IP ID
retirement fence. [Linux Ethernet queue default](https://github.com/torvalds/linux/blob/v6.12/include/net/pkt_sched.h#L13)

The NIC adapter maintains four TX and eight RX leases. It checks completion
identity, cookie, lease, length and status before returning buffers. RX is copied
before processing or reposting. Owner scans precede poll waits; the initial
fixture bounds idle waits at ten milliseconds for timer progress. Shutdown cancels
RX, drains all returned leases, unregisters buffers and then releases mappings.
Timeout is not proof of device retirement.

## IPv4, ICMP and bounded resources

IPv4 validates lengths, checksum, flags, fragment extent and options. Local
packets do not have their TTL decremented; this is an end host, not a router.
Grossly malformed framing is discarded. Semantically invalid RR/Timestamp
pointers produce a rate-limited Parameter Problem. Unknown well-framed options
are ignored; source routes return source-route-failed rather than enabling
forwarding. Echo replies preserve/update RR and Timestamp options, with non-UTC
timestamps marked explicitly.

Reassembly keys contain domain/interface/generation, source/destination, protocol
and IP ID. Expiry is fixed at first admission, never refreshed. Every overlap,
including a duplicate, poisons the key until its original deadline. Conflicting
final extents and ECN combinations also fail. A missing fragment expires after
30 seconds; a valid retained first fragment permits a rate-limited reassembly
Time Exceeded error. Queue records, checked headers and sparse payload pages
grow as fragments arrive. All IPv4 receive owners charge those allocations to
one provider budget, with a Linux-style 4 MiB default and a writable
`net.ipv4.ipfrag_high_thresh`. The 16-bit total length bounds the assembled
datagram, including the first fragment's header and options. Completion produces
a fresh private datagram. [Linux IPv4 fragment budget](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/ip_fragment.c#L623-L651)

ICMP checks message checksums, suppresses errors for errors/noninitial fragments
and L2 group input, and quotes the original header plus eight bytes. Protocol
Unreachable is generated until the requested upper protocol is installed.
Errors are matched against indexed transmitted first-fragment metadata, including
source, destination, next hop, ID, protocol, length and eight transport bytes.
An IPv4 match expires after 30 seconds or is consumed by an accepted error.
IPv6 and IPv4 share a provider-wide quote history byte budget. The default
allows 212,992 bytes per address family for each discovered hardware queue
group. Records grow with demand and an owner under
pressure reuses its own oldest slot. Linux checks live TCP send sequence state
and uses UDP socket lookup. Tunix retains exact transmitted prefixes across
its service and owner boundaries. [Linux TCP](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/tcp_ipv4.c#L517-L525) · [Linux UDP](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/udp.c#L675-L700) Redirects and source quench are ignored.

Validated fragmentation-needed errors can lower PMTU, with a 68-byte floor
and a ten-minute expiry. Zero-MTU legacy errors use the RFC 1191 plateau
sequence. Exceptions allocate on demand and match the destination and
transmitted next hop. Each owner uses the Linux IPv4 geometry of 2,048 buckets
with randomized oldest-entry reclaim within each bucket. The expiry index
retires old entries in batches. [Linux route-exception limits](https://github.com/torvalds/linux/blob/v6.12/include/net/ip_fib.h#L74-L77)

`take_error()` copies bounded metadata for future transport owners.

| Per-owner profile bound | Limit |
| --- | --- |
| IPv4 total length | 65,535 bytes including the header |
| Ethernet frame size | 1,514 bytes for the admitted non-jumbo link profile |
| Copied error events | 16 |
| Unsolicited response budget (ARP replies, ICMP) | 32 per second, no accumulated burst credit |

Exhaustion drops or refuses new work. A failed fragment admission releases any
partial allocation and preserves the existing queue until completion or expiry.
Counters distinguish malformed, filtering and capacity failures. Loopback and
physical transmission share the transmit bounds.

## Provenance and validation

FreeBSD stable/15 revision `646a485c3b2f08906b3a75da656da3466438e758` supplies the
reviewed protocol workflows. `third_party/freebsd-net/INTERNET-PORT.md` maps native
adaptations and deliberate changes to exact source paths. Original reference
hashes and copyright notices remain intact. This is not the complete FreeBSD
stack or a general foreign-kernel compatibility layer.

- `make test-network-internet`: host ASan/UBSan against production headers,
  explicit clocks, checksums, routes/local selection, ARP failure/isolation,
  reordered/overlapping/expired fragments, option errors, PMTU quote validation,
  minimum-MTU fragmentation, queue resizing and bounded hostile input.
- `make test-userspace`: the same protocol cases inside Tunix, with a required
  completion marker.
- `make test-network-internet-live` and `test-network-internet-live-uefi`:
  two protected NICs plus all N2 restart/retirement checks. Select
  `IOMMU_TEST_VENDOR=amd` or `intel`; `NIC_TEST_MULTI_UNIT=1` adds two IOMMU engines.
  Run VMs sequentially. Independent peer packet transcripts and commands are
  retained under `build/nic-multi/results/`.

The live peer checks exact echoed payloads, ARP isolation, valid and forged PMTU
quotes, reordered receive fragments, a 12,240-byte echoed payload fragmented on
output, and quoted ICMP
errors. Fresh driver attachments repeat the protocol session. Host tests add
loss/overlap/expiry/flood cases without waiting for real timer intervals.
All eight BIOS/UEFI × AMD-Vi/VT-d × one/two-engine profiles passed on the 9950X,
each validating five Internet sessions (40 outgoing protocol frames) alongside
260 N2 raw/shared frames. Host/native protocol tests and required-MWAITX,
AUTO, masked fallback and UEFI required-MWAITX regressions passed. Doxygen builds
without warnings. Functional QEMU evidence does not qualify physical NICs or
throughput.

Protocol references: [IPv4](https://www.rfc-editor.org/rfc/rfc791),
[ARP](https://www.rfc-editor.org/rfc/rfc826),
[host requirements](https://www.rfc-editor.org/rfc/rfc1122),
[PMTU discovery](https://www.rfc-editor.org/rfc/rfc1191),
[Internet checksum](https://www.rfc-editor.org/rfc/rfc1071), and
[/31 links](https://www.rfc-editor.org/rfc/rfc3021), and
[IPv4 ID rules](https://www.rfc-editor.org/rfc/rfc6864).
