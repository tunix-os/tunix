# IPv6 and DHCPv6

IPv6 runs in `network-srv` with the existing protected NIC transport. Protocol
state belongs to logical owners and tolerates CPU migration. ARP/IPv4 remains
independent; IPv6 does not require an IPv4 address. The implementation is an
endpoint stack, with no forwarding, NAT66, IPsec or DHCPv6 prefix delegation.

## Protocol and ownership boundaries

`network/ipv6/` contains network-order addresses, checked packet parsing,
Neighbor Discovery, per-link configuration, multicast reporting, reassembly and
the link controller. `autoconf/dhcp6_*` contains DHCPv6 framing, leases and the
client state machine. Neighbor-cache misses and fragment assembly can allocate
private backing.
The existing shared checksum helper retains its optional AVX2 accumulation.

The parser follows checked header lengths inside the declared IPv6 payload.
Each option header uses Linux's default of eight non-padding TLVs, with separate
padding validation. Unsupported AH, ESP and jumbograms have explicit outcomes.
[Linux IPv6 option policy](https://www.kernel.org/doc/html/v6.12/networking/ip-sysctl.html)
UDP requires a checksum. ICMPv6 errors correlate checked quotes with indexed
transmit evidence retained for up to 60 seconds. History allocations share the
[IPv4 and IPv6 provider budget](runtime-tuning.md). PMTU
reductions clamp to 1280 and expire after ten minutes. The exception cache
allocates per validated destination and next hop, using 1,024 buckets and
randomized collision reclaim per owner. A route change to a different next
hop drops the old path's MTU from the current lookup. TCP adapts its MSS.
[Linux IPv6 route exceptions](https://github.com/torvalds/linux/blob/v6.12/net/ipv6/route.c#L1609-L1627)
UDP and ICMP can source-fragment within the admitted datagram bound. Echo
responses retain the full admitted payload; diagnostic quotes stay within the
minimum-MTU packet bound.
Transmit keeps one demand-allocated payload per queued datagram. A ready
next hop gets one frame per turn before rotating behind other ready peers.
The fragment cursor advances only after the NIC accepts the frame. Unresolved
next hops use Linux's 212,992-byte default and evict their oldest queued
datagrams under pressure. Each link queue also has an aggregate byte budget.
Expiry, link reset and failed neighbor discovery release queued payloads.
[Linux neighbor queues](https://github.com/torvalds/linux/blob/v6.12/net/core/neighbour.c#L1146-L1160)

Incomplete, nonpoisoned reassembly with a retained first fragment emits a
rate-limited Time Exceeded response after 60 seconds.

Fragment queues include the source, destination and
32-bit identification within one admitted link; overlaps poison that identity
until expiry. Queues and sparse payload pages grow as fragments arrive. The
checked 16-bit IPv6 payload length bounds each reassembled datagram. All link
owners charge queue records, index storage, received pages and first-fragment
prefixes to one provider budget, which defaults to Linux's 4 MiB
`net.ipv6.ip6frag_high_thresh`. A full budget refuses additional backing
without losing existing fragments. Completion, expiry, link reset and provider
exit return the charges. [Linux fragment defaults](https://github.com/torvalds/linux/blob/v6.12/include/net/ipv6.h#L508-L510)
Neighbor Discovery rejects Fragment headers, including atomic fragments.

Each link has one control owner for DAD/RA/SLAAC/DHCP/MLD. Negotiated NIC queues
have private neighbor, fragment, recent-output and PMTU state with copied link
configuration. TCP/UDP steer to logical socket owners; fragments converge by
complete reassembly identity. ND and checked error quotes fan out to queue
owners, but only the control owner answers ND or publishes policy. Fragment IDs
are partitioned between queues; wrap imposes a 60-second reuse interval. No
ordinary service thread is pinned to a CPU.

The control owner performs DAD before an address is usable. Initial interface
identifiers use EUI-64; privacy and stable opaque identifiers are future policy.
Neighbor entries distinguish INCOMPLETE, REACHABLE, STALE, DELAY and PROBE.
STALE entries can transmit while reachability is checked. Each queue owner grows
its address index and deadline heap on demand. It uses Linux NDISC's soft/hard
collection defaults of 512/1,024 entries per owner. Pressure evicts old idle
entries while preserving pending resolution and probes. Expiry work is batched
independently of cache size. [Linux NDISC defaults](https://github.com/torvalds/linux/blob/v6.12/net/ipv6/ndisc.c#L99-L132)

RA default routers,
on-link prefixes and address lifetimes are independent. SLAAC uses /64 autonomous
prefixes and the unauthenticated two-hour valid-lifetime reduction rule.
Deprecation affects source selection; expiry withdraws the address.

MLDv2 reports publish solicited-node memberships, with MLDv1 querier
compatibility. The e1000e and reviewed Realtek filters receive multicast without
unicast promiscuity. The service checks actual destination membership. Hardware
multicast acceptance does not confer application subscription authority.

## Sockets and dispatch

Native IPv6 stream/datagram kinds are 5/6. Existing IPv4 kinds and their eight-byte
address envelope remain unchanged. IPv6 has a 24-byte address envelope with
16 address bytes, network-order port and explicit interface scope. Equal
link-local bits on different links identify distinct endpoints.

The public API uses `AF_INET6` and `sockaddr_in6`; `sin6_scope_id` names an admitted
interface for link-local addresses. IPv4-mapped addresses are rejected until a
separate dual-stack policy is implemented. `IPV6_V6ONLY` reads as one; setting
it to zero returns ENOTSUP, rather than claiming mapped-address support. TCP shares the existing SYN cache,
listener/accept ledger, congestion/retransmission machinery, window scaling and
pooled receive buffers. MSS and path-error overhead account for the IPv6 header.

IPv6 direct I/O uses the same process/provider groups and owner lanes as IPv4.
Additional IPv6 metadata occupies previously unused space at the ends of the
request/response pages, preserving IPv4 field offsets. Kernel-stamped kind
selects the envelope. Fork inheritance, descriptor rights, revocation, checked
copyout and no-replay rules remain those in [direct sockets](network-direct.md).

## DHCPv6

A provider uses one MAC-derived DUID-LL with a separate stable IAID per admitted
interface. AUTO starts IA_NA acquisition on an RA managed flag, or an
Information-request on the other-configuration flag. Clearing an RA flag does
not revoke an existing lease. Explicit modes override this startup advice.

The client supports Advertise/Request and Rapid Commit, randomized retransmission,
renewal, rebinding, preferred/valid lifetimes, Information Refresh, Release and
Decline. IA_NA addresses undergo DAD. Omitted old addresses retain their original
lifetimes; an explicit zero valid lifetime withdraws an address. DHCPv6 never
creates an on-link prefix or default router. RFC 9915 is the wire reference;
the obsolete Server Unicast option is ignored and client exchanges use multicast.
Binding storage follows validated IA_NA option lengths. DAD returns conflicting
addresses, and Decline sends only those addresses. The client admits a lease
when all retained bindings and the actual DUIDs fit its unfragmented Renew
datagram. Renew and Rebind omit expired bindings.

## DNS and persistent configuration

DNS can use IPv4 or IPv6 UDP/TCP upstreams through the same owner-local transport.
DHCPv6 DNS/search and RA RDNSS/DNSSL contributions have independent lifetimes;
one router cannot withdraw another's contribution. Static matched scopes win
and never fall through on failure. Global static upstreams replace learned
general-purpose upstreams. See [DNS policy](network-dns.md) for mixed-family
files, options and scope administration.
DHCPv6 lists follow the received option lengths. The transmit limit follows
the IPv6 minimum MTU independently. RA option parsing uses the validated packet
extent. Live RA contributions allocate on demand with systemd-networkd's
64-entry budget per kind and link. A retained contribution is keyed by router
and value, so duplicate values from independent routers have independent timers.
[systemd DHCPv6 lease parsing](https://github.com/systemd/systemd/blob/v257/src/libsystemd-network/sd-dhcp6-lease.c)
[systemd-networkd RA admission](https://github.com/systemd/systemd/blob/v257/src/network/networkd-ndisc.c)

`/etc/network/interfaces` accepts separate `inet` and `inet6` stanzas for one
interface. An `auto` directive selects both; IPv4 and IPv6 policy apply in order,
not as a cross-family transaction. IPv6 manual addresses/routes replace one
link's set atomically after full preflight; DAD remains asynchronous.

```text
auto en525400123456
iface en525400123456 inet dhcp
iface en525400123456 inet6 auto
```

IPv6 methods are `auto`, `static`, `dhcp` (IA_NA) and `dhcp-info`. Static uses
`address PREFIX/LENGTH` and optional `gateway ADDRESS`.
`ifquery` includes family in text/JSON output. Fresh QEMU NAT roots enable
`inet6 auto`; physical deployment must use its own reviewed network policy.

## Management

The additive `TU_NET_IPV6` operation fits the existing management envelope without
changing its size. Inspection is descriptor-scoped. Mutations require configure
rights, exact provider/attachment identity and the observed IPv6 generation.
The runtime pauses owners and retires real NIC TX before changing manual policy.
Address addition starts DAD asynchronously; success is not a claim that DAD has
already completed. DHCP renew/release commands are asynchronous too.

```
ip -6 addr show
ip -6 route show
ip -6 addr add 2001:db8:1::10/64 dev INTERFACE
ip -6 route add default via fe80::1 dev INTERFACE
ip -6 dhcp show INTERFACE
ip -6 dhcp auto INTERFACE
ip -6 dhcp renew INTERFACE
ip -6 dhcp release INTERFACE
```

`ip -6 dhcp off|info|addresses INTERFACE` selects explicit DHCPv6 policy.
Inspection can use `-j` for address/route JSON. Address state and origin are
published separately from permission or assignment authority.

## Validation

`test-network-ipv6`, `test-network-dhcp6` and `test-network-ipv6-sockets` exercise
packet bounds, long extension chains, checksums, DAD, neighbor growth and transitions,
RA/SLAAC lifetime rules,
fragment overlaps and shared-budget pressure, DHCPv6 correlation/timers and shared TCP/UDP socket code under
ASan/UBSan. IPv6 and DHCPv6 primitives also run as native userspace tests.

The NIC fixture's independent Python IPv6 peer checks actual Ethernet packets.
It supplies RA and DHCPv6 responses and echoes link-local/global UDP. Live tests
cover `::1` UDP/TCP, failed address copyout, direct enrollment, per-link scope,
DAD and IA_NA socket binding across service replacement. Its `.ipv6.json` evidence
records actual DAD, RS, MLD, UDP and DHCPv6 exchanges. Hostname tests exercise
learned RA/DHCP search scopes, IPv6 DNS UDP and truncated-to-TCP fallback.
`NIC_TEST_DHCP6_BINDINGS=37` makes each scripted peer offer 37 addresses.
The fixture checks the complete Request list and every DAD probe.
`test-httpget-ipv6[-uefi]` checks IPv6 literal/hostname downloads, HTTP framing,
file hashes and clean ext2 persistence. The Linux and FreeBSD TCP peer targets
exercise both families with their real TCP stacks. These emulator results do
not qualify physical IPv6 LAN interoperability or throughput.

The November 11, 2026 Ryzen KVM qualification passed the host sanitizer suite,
native userspace, all eight BIOS/UEFI × Intel/AMD × one/two-IOMMU NIC profiles,
virtio/mixed multiqueue profiles, real Linux/FreeBSD dual-family TCP peers,
required-MWAITX/AUTO/masked fallback, and a full-LTO UEFI NIC profile. BIOS/UEFI
IPv6 HTTP downloads passed exact file verification and clean ext2 checks.
The scripted peer reduces RA MTU after SYN admission to exercise local EMSGSIZE,
MSS reduction and retransmission, alongside its existing loss/reorder scenario.
Doxygen completed with zero warnings. See [measurements](network-benchmark.md)
for the separately qualified IPv4/IPv6 comparison.

## Deliberate limits

Manual addresses, routes, and solicited-node memberships allocate as needed.
Router advertisements can supply any number of Prefix Information Options within
the packet. Learned prefixes and default routers reuse expired entries. New SLAAC
addresses follow Linux's default limit of 16 total active records on a link when
evaluating an automatic add. `net.ipv6.slaac_max_addresses` sets that limit
for each link. Zero disables it, and reductions affect only new SLAAC
addresses. Manual edits and DHCPv6 use separate admission rules.
[Linux max_addresses](https://www.kernel.org/doc/html/v6.12/networking/ip-sysctl.html)

A sealed management vector carries
whole-link replacements within the shared-memory budget. The original 48-record
inline replacement remains available. Inspection is paginated.

This is an IPv6 endpoint stack, not a full IPv6 router or complete socket-option
implementation. Mapped IPv4 endpoints, application multicast subscriptions,
redirect route caches, AH/ESP, jumbograms and privacy identifiers are unsupported.
The parser bounds extension traversal; unsupported/malformed extension packets
may be discarded without a Parameter Problem response. Source selection uses
scope, deprecation and longest matching prefix, with route prefix/metric ranking
across admitted links; it does not implement every RFC 6724 policy-table rule.
DHCPv6 does not implement prefix delegation, a relay/server or authenticated
Reconfigure. These are separate extensions, not silently emulated capabilities.

Standards: [IPv6](https://www.rfc-editor.org/rfc/rfc8200),
[Neighbor Discovery](https://www.rfc-editor.org/rfc/rfc4861),
[SLAAC](https://www.rfc-editor.org/rfc/rfc4862),
[RA DNS](https://www.rfc-editor.org/rfc/rfc8106), and
[DHCPv6](https://www.rfc-editor.org/rfc/rfc9915).

## Physical N100 qualification

The November 11, 2026 [native N100 run](n100-hardware.md#ipv6-and-dhcpv6-endpoint-qualification-2026-11-11)
passed real-LAN SLAAC/RA DNS, full-MTU ICMPv6, scoped/fragmented UDP, physical
TCP downloads, and controlled DUID-restricted DHCPv6 information/address,
renew/rebind/release and expiry tests. Address/DNS withdrawal preserved SLAAC
connectivity. A saved 64-MiB file passed Linux hash verification and clean ext2
checks after ACPI reboot. A public IPv6 hostname HTTP fetch also matched Linux
byte-for-byte. Both native boots used ACPI-PM after common-TSC qualification
refusal; their timings do not qualify required WAITPKG operation. These results
extend the emulator evidence to this
reviewed Realtek/VT-d board; broader server/platform interoperability remains
separate qualification.
