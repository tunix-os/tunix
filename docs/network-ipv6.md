# IPv6 and DHCPv6

IPv6 runs in `network-srv` with the existing protected NIC transport. Protocol
state belongs to logical owners and tolerates CPU migration. ARP/IPv4 remains
independent; IPv6 does not require an IPv4 address. The implementation is an
endpoint stack, with no forwarding, NAT66, IPsec or DHCPv6 prefix delegation.

## Protocol and ownership boundaries

| Owner | State and work |
| --- | --- |
| Link control owner | Run duplicate address detection (DAD), router advertisement (RA) processing, SLAAC, DHCPv6 and multicast listener discovery (MLD). Only this owner answers Neighbor Discovery (ND) or publishes link policy. |
| NIC queue owner | Keep a private neighbor cache, fragment queues, transmit history, path MTU exceptions and a copy of link configuration. Fan out ND and checked ICMPv6 error quotes to queue owners. |
| Logical socket owner | Receive steered TCP/UDP packets. Fragments converge on one reassembly owner by their complete identity before transport delivery. Logical ownership survives CPU migration. |

The IPv6 wire and link implementation is under `network/ipv6/`. DHCPv6 framing, leases and the client state machine are under `autoconf/dhcp6_*`. Neighbor misses and reassembly may allocate private backing. Checksums reuse the shared helper with optional AVX2 accumulation.

### Packet admission and path MTU

| Input | Checks and outcome |
| --- | --- |
| Extension headers | Follow checked lengths within the declared payload. Validate padding separately and allow up to eight non-padding TLVs per option header. AH, ESP and jumbograms are unsupported. [Linux option policy](https://www.kernel.org/doc/html/v6.12/networking/ip-sysctl.html) |
| UDP and ICMPv6 echo | UDP requires a checksum. Echo replies retain the full admitted payload. Diagnostic quotes fit a minimum-MTU packet. |
| ICMPv6 error | Correlate the checked quote with indexed transmit evidence retained for up to 60 seconds. IPv4 and IPv6 charge one [provider history budget](runtime-tuning.md). |
| Valid MTU reduction | Clamp PMTU to at least 1280 bytes and expire it after ten minutes. Key exceptions by destination and next hop. A route through another hop ignores the old exception. TCP adjusts MSS. UDP and ICMP may source-fragment. |

Each owner allocates PMTU exceptions on demand across 1,024 buckets with randomized collision reclaim. [Linux IPv6 route exceptions](https://github.com/torvalds/linux/blob/v6.12/net/ipv6/route.c#L1609-L1627)

### Transmission and reassembly

| Queue event | Progress and resource ownership |
| --- | --- |
| Next hop ready | Retain one allocated payload per queued datagram. Send one frame per ready peer per turn. Advance the fragment cursor only after NIC acceptance. Queues partition fragment IDs and impose a 60-second reuse interval at wrap. |
| Next hop unresolved | Default to 212,992 bytes per next hop and evict its oldest queued datagrams under pressure. A separate aggregate byte budget covers the link queue. Expiry, link reset and failed discovery release payloads. [Linux neighbor queues](https://github.com/torvalds/linux/blob/v6.12/net/core/neighbour.c#L1146-L1160) |
| Fragment arrival | Key by link, source, destination and 32-bit ID. Overlap poisons the identity until expiry. The checked 16-bit payload length bounds the assembled datagram. ND rejects even atomic Fragment headers. |
| Reassembly pressure | Charge queue records, index storage, sparse payload pages and first-fragment prefixes to one provider-wide `net.ipv6.ip6frag_high_thresh` budget (4 MiB default). Refuse new backing while preserving retained fragments. [Linux fragment defaults](https://github.com/torvalds/linux/blob/v6.12/include/net/ipv6.h#L508-L510) |
| Retirement | Completion, expiry, link reset and provider exit return charges. After 60 seconds, an incomplete, unpoisoned queue with its first fragment can send a rate-limited Time Exceeded response. |

### Address and neighbor state

- **Address admission.** The control owner runs DAD before use. The initial interface identifier uses EUI-64. Privacy and stable opaque identifiers are future policy.
- **Neighbor reachability.** Entries move among INCOMPLETE, REACHABLE, STALE, DELAY and PROBE. A STALE entry can send while the owner verifies reachability. Each owner grows its address index and deadline heap on demand. Collection defaults to soft/hard thresholds of 512/1,024 entries, evicts old idle entries and preserves pending resolution and probes. Expiry work is batched independently of cache size. [Linux NDISC defaults](https://github.com/torvalds/linux/blob/v6.12/net/ipv6/ndisc.c#L99-L132)
- **Router advertisements.** Default routers, on-link prefixes and address lifetimes expire independently. SLAAC uses autonomous /64 prefixes and applies the two-hour rule to unauthenticated valid-lifetime reductions. Deprecation affects source selection. Expiry withdraws the address.
- **Multicast.** MLDv2 reports solicited-node membership and supports MLDv1 queriers. The e1000e and reviewed Realtek filters receive multicast without unicast promiscuity. The service still checks destination membership. Hardware acceptance grants no application subscription rights.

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

Each provider has one MAC-derived DUID-LL. Each admitted interface has a separate stable IAID.

| Event | DHCPv6 client behavior |
| --- | --- |
| RA received in AUTO mode | Start IA_NA address acquisition on the managed flag, or an Information-request on the other-configuration flag. Clearing a flag leaves existing leases intact. Explicit modes override this startup advice. |
| Acquire | Use Advertise/Request or Rapid Commit with randomized retransmission. Use multicast for client exchanges and ignore the obsolete Server Unicast option. |
| Admit addresses | Size storage from validated IA_NA option lengths. All retained bindings and actual DUIDs must fit an unfragmented Renew. Perform DAD and Decline only the conflicting addresses. |
| Renew or rebind | Respect preferred and valid lifetimes and omit expired bindings. An omitted old address keeps its previous lifetimes. An explicit zero valid lifetime withdraws it. |
| Information refresh or release | Refresh learned information or release the lease. On-link prefixes and default routers come from link policy and RAs, independently of DHCPv6. |

The wire reference is [RFC 9915](https://www.rfc-editor.org/rfc/rfc9915).

## DNS and persistent configuration

### DNS sources and precedence

| Source | Selection and lifetime |
| --- | --- |
| Static resolver policy | A matched scope wins, including on lookup failure. Global static upstreams replace learned general-purpose upstreams. See [DNS policy](network-dns.md). |
| DHCPv6 DNS and search options | Lists follow received option lengths. The transmit limit independently follows the IPv6 minimum MTU. |
| RA RDNSS and DNSSL | Validate options within the packet. Key each contribution by router and value. Independent routers can advertise the same value with different timers. One cannot withdraw another's contribution. |
| Live RA budget | Allocate contributions on demand with a budget of 64 entries per kind per link. DHCPv6 and RA data retain independent lifetimes. |

DNS can contact IPv4 or IPv6 upstreams over UDP or TCP through the same owner-local transport. [systemd lease parsing](https://github.com/systemd/systemd/blob/v257/src/libsystemd-network/sd-dhcp6-lease.c) · [systemd-networkd RA admission](https://github.com/systemd/systemd/blob/v257/src/network/networkd-ndisc.c)

### Interface configuration

`/etc/network/interfaces` accepts separate `inet` and `inet6` stanzas for one
interface. An `auto` directive selects both; IPv4 and IPv6 policy apply in order,
not as a cross-family transaction. IPv6 manual addresses/routes replace one
link's set atomically after full preflight; DAD remains asynchronous.

```text
auto en525400123456
iface en525400123456 inet dhcp
iface en525400123456 inet6 auto
```

| `iface NAME inet6` method | Requested configuration |
| --- | --- |
| `auto` | Accept RA/SLAAC and use RA flags to select DHCPv6 behavior. Fresh QEMU NAT roots use this method. |
| `static` | Supply `address PREFIX/LENGTH` and optionally `gateway ADDRESS`. |
| `dhcp` | Request IA_NA addresses. |
| `dhcp-info` | Request configuration information. |

`ifquery` includes the family in text and JSON output. Use a network policy appropriate to the physical link when deploying.

## Management

| Task | Command example |
| --- | --- |
| Inspect addresses or routes | `ip -6 addr show` or `ip -6 route show`. Add `-j` for JSON. |
| Add an address | `ip -6 addr add 2001:db8:1::10/64 dev INTERFACE`. Success starts DAD. Inspect the address state to see when it is usable. |
| Add a default route | `ip -6 route add default via fe80::1 dev INTERFACE` |
| Inspect or configure DHCPv6 | `ip -6 dhcp show INTERFACE`. Replace `show` with `auto`, `off`, `info` or `addresses` to select policy. |
| Renew or release a lease | `ip -6 dhcp renew INTERFACE` or `ip -6 dhcp release INTERFACE`. Both are asynchronous. |

`TU_NET_IPV6` uses the existing management envelope. Inspection requires a scoped descriptor. Mutation also requires configure rights, exact provider and attachment identities, and the observed IPv6 generation. Before changing manual policy the runtime pauses owners and retires actual NIC TX. Published address state and origin confer no assignment rights.

## Validation

| Test or peer | Evidence |
| --- | --- |
| `test-network-ipv6`, `test-network-dhcp6`, `test-network-ipv6-sockets` | ASan/UBSan checks packet bounds, extension chains, checksums, DAD, neighbor growth and transitions, SLAAC lifetimes, fragment overlap and budget pressure, DHCPv6 correlation/timers and shared TCP/UDP code. IPv6 and DHCPv6 primitives also run in native userspace. |
| NIC fixture with independent Python peer | Actual RA, DHCPv6, DAD, RS, MLD and UDP exchanges in `.ipv6.json`. Covers link-local/global UDP, `::1` TCP/UDP, failed copyout, direct enrollment, per-link scope, and DAD/IA_NA binding across provider replacement. DNS tests use learned search scopes, IPv6 UDP, and TCP on truncation. |
| `NIC_TEST_DHCP6_BINDINGS=37` | Each peer offers 37 addresses. Check the complete Request list and every DAD probe. |
| `test-httpget-ipv6[-uefi]` | Literal and hostname downloads, HTTP framing, file hash and clean ext2 persistence. |
| Linux and FreeBSD TCP peers | Exercise both families against independent TCP stacks. See the physical N100 results below for LAN coverage. |

The November 11, 2026 Ryzen KVM qualification passed the host sanitizer suite,
native userspace, all eight BIOS/UEFI × Intel/AMD × one/two-IOMMU NIC profiles,
virtio/mixed multiqueue profiles, real Linux/FreeBSD dual-family TCP peers,
required-MWAITX/AUTO/masked fallback, and a full-LTO UEFI NIC profile. BIOS/UEFI
IPv6 HTTP downloads passed exact file verification and clean ext2 checks.
The scripted peer reduces RA MTU after SYN admission to exercise local EMSGSIZE,
MSS reduction and retransmission, alongside its existing loss/reorder scenario.
See [measurements](network-benchmark.md)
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

| Area | Supported boundary |
| --- | --- |
| Host networking | Endpoint operation only. Forwarding, NAT66, redirect route caches and IPsec AH/ESP are outside this implementation. |
| Packets and sockets | Ordinary IPv6 lengths and scoped native addresses. Jumbograms, mapped IPv4 socket endpoints, application multicast subscriptions and the full option set are unsupported. Unsupported or malformed extension packets may be discarded without Parameter Problem. |
| Address policy | Route prefix and metric rank links. Scope, deprecation and longest matching prefix select a source. Privacy identifiers and the full RFC 6724 policy table are outside this profile. |
| DHCPv6 | Client-side information and IA_NA address configuration. Prefix delegation, relay/server operation and authenticated Reconfigure are unsupported. |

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
