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
are rejected. An unresolved neighbor gets three one-second attempts, then a
one-second failure hold-down. Reachable entries expire after 60 seconds.
Unresolved entries are never evicted to admit a flood.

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
Pending packets expire after four seconds. Entire fragment trains reserve frame
capacity before publication; backpressure cannot duplicate an already queued
prefix. TX buffers remain leased until validated terminal CQEs.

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
Time Exceeded error. Completion produces a fresh private datagram.

ICMP checks message checksums, suppresses errors for errors/noninitial fragments
and L2 group input, and quotes the original header plus eight bytes. Protocol
Unreachable is generated until the requested upper protocol is installed.
Errors are matched against recent transmitted first-fragment metadata, including
source/destination/ID/protocol/length and eight transport bytes. This is correlation,
not cryptographic authentication. Forged/truncated/unmatched quotes cannot alter
PMTU or emit a transport error event. Redirects and source quench are ignored.

Validated fragmentation-needed errors can lower PMTU, never raise it, with a
68-byte floor and a ten-minute expiry. Zero-MTU legacy errors use the RFC 1191
plateau sequence. `take_error()` copies bounded metadata for future transport
owners; no pointer into a received packet escapes.

| Per-owner profile bound | Limit |
| --- | --- |
| Datagrams | 8192 bytes including IPv4 header |
| Pending packets / neighbors | 16 / 16 |
| Reassembly | 8 datagrams, 256 fragments each, fixed backing |
| Frame output queue | 256 frames of at most 1514 bytes |
| Recent transmitted quotes / PMTU entries | 32 / 16 |
| Copied error events | 16 |
| Control responses (ARP/ICMP) | 32 per second, no accumulated burst credit |

Bounds are internal profile choices, not public ABI constants. Exhaustion drops
or refuses work without allocation, eviction of live reassembly or unbounded
retry. Counters distinguish malformed/filter/capacity failures. These fixed
private pools prioritize explicit accounting; sizing and packet-copy optimization
are reported in the network measurements. Loopback and physical operations share bounded admission.

## Provenance and validation

FreeBSD stable/15 revision `646a485c3b2f08906b3a75da656da3466438e758` supplies the
reviewed protocol workflows. `third_party/freebsd-net/INTERNET-PORT.md` maps native
adaptations and deliberate changes to exact source paths. Original reference
hashes and copyright notices remain intact. This is not the complete FreeBSD
stack or a general foreign-kernel compatibility layer.

- `make test-network-internet`: host ASan/UBSan against production headers,
  explicit clocks, checksums, routes/local selection, ARP failure/isolation,
  reordered/overlapping/expired fragments, option errors, PMTU quote validation,
  minimum-MTU fragmentation and bounded hostile input.
- `make test-userspace`: the same protocol cases inside Tunix, with a required
  completion marker.
- `make test-network-internet-live` and `test-network-internet-live-uefi`:
  two protected NICs plus all N2 restart/retirement checks. Select
  `IOMMU_TEST_VENDOR=amd` or `intel`; `NIC_TEST_MULTI_UNIT=1` adds two IOMMU engines.
  Run VMs sequentially. Independent peer packet transcripts and commands are
  retained under `build/nic-multi/results/`.

The live peer checks exact echoed payloads, ARP isolation, valid and forged PMTU
quotes, reordered receive fragments, MTU-sized output fragments and quoted ICMP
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
