# Internet layer

The Internet layer in `userspace/services/network/internet/` implements IPv4 end-host delivery over Ethernet and loopback. Each admitted link owns its ARP, fragmentation, ICMP and path MTU state. [UDP](network-udp.md) and [TCP](network-tcp.md) connect application sockets to these owners. For boot and administrative policy, see [network configuration](network-configuration.md).

## Ownership and routing

One thread owns an admitted interface's mutable neighbor, fragment, output and
PMTU state. It receives immutable private packet snapshots and an explicit
monotonic nanosecond clock. No callback may reenter an owner or retain a borrowed
packet view. Shutdown rejects new sends and clears protocol state; NIC leases
are retired separately, with backing retained on uncertain completion.

A configuration builder seals a `RouteSnapshot` before sharing it. Keep it alive while selecting a route. Domain, interface and generation identify the attachment across replacement. A snapshot carries routing information only.

| Selection step | Rule |
| --- | --- |
| Local delivery | Call `local()` before physical `select()`. Queue work to the selected owner. Loopback uses 127/8 and never touches ARP or a NIC. |
| Egress route | Choose the longest prefix, then lowest metric, then interface identity. Gateways must be on-link. Direct prefixes must fit the configured subnet. /31 supports point-to-point hosts and /32 a host prefix. |
| Automatic source | Choose the longest on-link prefix for the next hop, then the first configured address in that prefix. |
| Explicitly bound source | Keep its owning attachment. Another subnet configured on that same link may provide the path to the next hop. |
| Ingress and replies | Physical ingress accepts only addresses configured on that interface. ARP requests use an on-link sender. ARP replies identify the queried address, and ICMP echo replies use the addressed local alias. |

Addresses on an attachment share its MTU. A configuration transaction supplies the record capacity for addresses and routes and rejects duplicate addresses in a domain. Forwarding, dynamic routing and multicast are outside this IPv4 profile.

## Persistent policy inspection

Run `ifquery` to validate and display `/etc/network/interfaces` from recovery or a fresh ext2 root. For the running configuration, use the [live management interface](network-configuration.md).

| `ifquery` selection | Output |
| --- | --- |
| `--interfaces FILE` | Read an alternate input file. |
| `--list`, `--auto` | List names or restrict results to automatic interfaces. |
| `--json` | Emit structured output. |
| Interface name | Filter the result after validating the entire file. |

For static IPv4, use `iface NAME inet static`, one or more `address A.B.C.D/PREFIX` entries and an optional on-link `gateway`. Each address needs a prefix, supplied inline or via `netmask`. Order selects the primary address within a subnet.

The file also accepts `auto`, `inet loopback`, DHCPv4 and separate [IPv6 stanzas](network-ipv6.md). DNS has its own policy file. The parser sizes storage from the input, rejects shell hooks and includes, and returns no partial policy on error.

## Packet and neighbor contracts

Wire decoders use byte loads, preserve the result on failure and trim Ethernet
padding using the IPv4 total length. IPv4 numbers use network-significance order,
independently of CPU byte order. The segmented checksum carries an odd byte
across segments and folds bounded chunks. The AVX2 path sums bounded blocks of
at least 256 bytes without reading past the extent; small tails and builds without
AVX2 use the scalar reference. There is no hardware checksum offload. See
[network measurements](network-benchmark.md) for the local and whole-service results.

### Neighbor admission and timing

| ARP event | Action |
| --- | --- |
| Packet arrives | Check Ethernet/IPv4 format, operation and sender MAC against the frame. Reject local duplicates, off-link claims and foreign targets. |
| Solicited reply or request addressed to this interface | Learn the neighbor. An unsolicited reply cannot replace it. Answer a probe with zero source IP without learning an entry. |
| Resolution pending | Allow up to three actual probe transmissions at one-second intervals. Hold a failure for one second. Reachable entries expire after 60 seconds. |
| Cache pressure | Each link owner grows its hash index and deadline heap on demand and preserves entries with queued work. The tunable soft/hard collection thresholds default to 512/1,024 entries. |

The collection defaults follow [Linux ARP](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/arp.c#L143-L175).

### Send acceptance and fragment IDs

A successful `send()` means the owner copied and retained the datagram. It can still be awaiting a frame or neighbor. No route, oversize/DF, closure and lack of capacity are explicit failures.

1. Each owner draws from a disjoint partition of the 16-bit IPv4 ID space for fragmentable output (65,536 IDs for one owner, 4,096 each for sixteen). Atomic DF datagrams skip this step.
2. When the partition is exhausted, drain local output and driver TX leases.
3. Wait two minutes before reuse. This per-source rule can backpressure non-DF traffic. There is no separate ID space per destination.

Worker-owned history survives address changes and interface reconstruction. Cold boot
and provider restart require a proven egress fence plus a two-minute recovery interval;
see [configuration and recovery](network-configuration.md).

| Pending work | Capacity and progress |
| --- | --- |
| Next-hop datagrams | Charge actual bytes and expire after four seconds. Default credit is 212,992 bytes per next hop, also used for the local path and packets waiting for frame capacity. A full queue preserves admitted packets and backpressures new work. |
| Scheduling | An expiry FIFO and per-peer ready rotation keep stalled peers off the regular TX scan. |
| IPv4 frames | Allocate blocks on demand up to the runtime default of 1,000 frames per owner. Advance a fragment train's offset only after committing a frame. Even a one-frame queue can finish a train across owner turns. |
| Expiry mid-train | Abandon the unsent suffix. Queued frames and driver TX leases still complete and count toward the ID retirement fence. |

The byte and frame defaults follow [Linux neighbor queue sizing](https://github.com/torvalds/linux/blob/v6.12/include/net/sock.h#L2643-L2651) and [Ethernet queue sizing](https://github.com/torvalds/linux/blob/v6.12/include/net/pkt_sched.h#L13).

The initial NIC fixture uses four TX and eight RX leases and a ten-millisecond maximum idle wait for timer progress. Scan before polling. Check completion identity, cookie, lease, length and status before returning buffers. Copy RX before processing or reposting. At shutdown, cancel RX, drain returned leases and unregister buffers before releasing mappings. A timeout cannot prove device retirement. See [runtime tuning](runtime-tuning.md) for deployed credit policy.

## IPv4, ICMP and bounded resources

| IPv4 input or option | Host response |
| --- | --- |
| Header, fragment or options | Validate lengths, checksum, flags and fragment extent. Discard grossly malformed framing. Preserve TTL for local delivery. |
| Record Route or Timestamp | A semantically invalid pointer produces a rate-limited Parameter Problem. Echo replies preserve or update valid options and mark non-UTC timestamps. |
| Unknown well-framed option | Ignore the option. |
| Source route | Return source-route-failed. |

### Fragment reassembly

Reassembly keys contain domain/interface/generation, source/destination, protocol
and IP ID. Expiry is fixed at first admission, never refreshed. Every overlap,
including a duplicate, poisons the key until its original deadline. Conflicting
final extents and ECN combinations also fail. A missing fragment expires after
30 seconds; a valid retained first fragment permits a rate-limited reassembly
Time Exceeded error.

Queue records, checked headers and sparse payload pages
grow as fragments arrive. All IPv4 receive owners charge those allocations to
one provider budget, with a Linux-style 4 MiB default and a writable
`net.ipv4.ipfrag_high_thresh`. The 16-bit total length bounds the assembled
datagram, including the first fragment's header and options. Completion produces
a fresh private datagram. [Linux IPv4 fragment budget](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/ip_fragment.c#L623-L651)

### ICMP error and path MTU processing

1. **Decide whether to reply.** Verify the ICMP checksum. Suppress errors for ICMP errors, noninitial fragments and L2 group input. For an uninstalled upper protocol, return Protocol Unreachable. Quote the original header and eight bytes.
2. **Match the quoted transmission.** Check source, destination, next hop, ID, protocol, length and eight transport bytes against indexed first-fragment evidence. An accepted error consumes the match. Otherwise IPv4 history expires after 30 seconds. Ignore redirects and source quench.
3. **Update the path.** A validated fragmentation-needed error can lower the destination/next-hop PMTU for ten minutes, with a 68-byte floor. A zero-MTU legacy error uses the RFC 1191 plateaus. `take_error()` returns a copy of bounded metadata for the transport owner.

| Retained state | Accounting and eviction |
| --- | --- |
| Quoted packets | IPv4 and IPv6 share a provider budget. The default allows 212,992 bytes per address family per discovered queue group. Entries grow on demand. Under pressure an owner reuses its own oldest slot. |
| PMTU exceptions | Allocate on demand. Each owner has 2,048 buckets, randomized oldest-entry reclaim within each bucket and batched expiration. |

Tunix keeps exact transmitted prefixes across its service boundary. Linux correlates TCP using live sequence state and UDP using socket lookup. [Linux TCP](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/tcp_ipv4.c#L517-L525) · [Linux UDP](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/udp.c#L675-L700) · [Route exception limits](https://github.com/torvalds/linux/blob/v6.12/include/net/ip_fib.h#L74-L77)

### Per-owner limits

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

| Test target | Coverage |
| --- | --- |
| `make test-network-internet` | Host ASan/UBSan against production headers, explicit clocks, checksums, routes/local selection, ARP failure/isolation, reordered/overlapping/expired fragments, option errors, PMTU quote validation, minimum-MTU fragmentation, queue resizing and bounded hostile input. |
| `make test-userspace` | The same protocol cases inside Tunix, with a required completion marker. |
| `make test-network-internet-live` and `test-network-internet-live-uefi` | Two protected NICs plus all N2 restart/retirement checks. Select `IOMMU_TEST_VENDOR=amd` or `intel`; `NIC_TEST_MULTI_UNIT=1` adds two IOMMU engines. Run VMs sequentially. Independent peer packet transcripts and commands are retained under `build/nic-multi/results/`. |

| Evidence | Result and scope |
| --- | --- |
| Independent live peer | Verified echoed bytes, ARP isolation, valid and forged PMTU quotes, reordered receive fragments, a 12,240-byte echo fragmented on output, and quoted ICMP errors. Repeated the session after driver reattachment. |
| Host and native checks | Protocol tests passed. The host fixture exercises loss, overlap, expiry and flood behavior under an explicit clock. Required-MWAITX, AUTO, masked fallback and UEFI required-MWAITX regressions also passed. |
| Ryzen 9950X KVM matrix | All eight BIOS/UEFI × AMD-Vi/VT-d × one/two-engine profiles passed. Each validated five Internet sessions (40 outgoing protocol frames) alongside 260 raw/shared NIC frames. This is functional VM evidence. See [network measurements](network-benchmark.md) for throughput. |

Protocol references: [IPv4](https://www.rfc-editor.org/rfc/rfc791),
[ARP](https://www.rfc-editor.org/rfc/rfc826),
[host requirements](https://www.rfc-editor.org/rfc/rfc1122),
[PMTU discovery](https://www.rfc-editor.org/rfc/rfc1191),
[Internet checksum](https://www.rfc-editor.org/rfc/rfc1071), and
[/31 links](https://www.rfc-editor.org/rfc/rfc3021), and
[IPv4 ID rules](https://www.rfc-editor.org/rfc/rfc6864).
