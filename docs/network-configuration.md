# Network configuration and administration

Normal init starts `network-srv` after optional NIC admission and selects its
process-bound socket context. It loads optional `/etc/network/network-srv.conf`
tuning and [static DNS policy](network-dns.md), then applies
`/etc/network/interfaces` with `ifup -a` before launching the shell. Children
inherit socket use. Configuration authority requires a separate grant.
Without NICs the service provides loopback. Init queries the boot-admitted NIC
count, starts the signed drivers and passes the ready scopes as one vector. Live interface configuration
supports static and DHCPv4 address policy, plus independent
[IPv6 SLAAC/static/DHCPv6 policy](network-ipv6.md).

See [plain HTTP downloads](httpget.md) for the native `httpget` utility and opt-in
QEMU NAT configuration.

## Enumerating interface addresses

Include `<ifaddrs.h>` and call `getifaddrs(&list)` to inspect the calling
process's network context. Each IPv4 or IPv6 address has a name, flags and
netmask. IPv4 broadcast addresses are present on broadcast links. IPv6
link-local addresses carry their scope ID. The list contains no link-layer
records. Release it with `freeifaddrs(list)`.

The call uses `TUNIX_NET_INSPECT` and needs no configuration privilege.
Confinement can deny ambient inspection. A failed call returns `-1` with
`errno` set and publishes no partial list.

## DHCPv4

`network/autoconf/dhcp4_wire.hpp` encodes Ethernet DHCPDISCOVER, DHCPREQUEST
(selection, renewal and rebinding), DHCPDECLINE and DHCPRELEASE. It decodes
OFFER, ACK and NAK into owning values. The caller supplies a transaction ID and
client MAC and must check the ingress attachment and UDP/IP framing. The decoder
checks echoed client identity, option lengths and END markers. It accepts up
to 1472 payload bytes and concatenates recognized options across the main
options, overloaded boot-file and overloaded server-name fields in that order.
Router and classless route lists grow with the validated option bytes.
Classless routes take precedence over the legacy Router option. An accepted
lease retains its route order in an immutable vector shared across owner
handoffs. The DNS list still uses the eight-entry resolver and observation
envelope. The caller checks the reply against the selected server and admits
the routes.

`dhcp4_lease.hpp` checks a matched ACK against the requested address and a
contiguous subnet mask. Initial ACKs must carry the requested address. Renewals
may omit it for the already bound address. The lease clock starts at the first
REQUEST submitted to the NIC in the exchange. Missing T1/T2 default to half and seven
eighths of the lease duration. Invalid timer ordering uses both defaults.
Expired replies fail and an infinite lifetime has no automatic timer. DNS,
route and MTU values still require configuration admission before publication.

A DHCP stanza enables the client asynchronously. The shell remains usable during
discovery and when a server is unavailable.

```text
auto en525400123456
iface en525400123456 inet dhcp
```

`ip dhcp show INTERFACE` reports the state, lease address, server, offered MTU,
monotonic expiry and DNS list. `ip dhcp renew INTERFACE` starts a renewal or a
fresh discovery. `ip dhcp release INTERFACE` sends a best-effort unicast RELEASE
and withdraws the lease. Discovery stays disabled after release until a renew
command or administrative down/up. Mutating commands require configure rights.

An interfaces-file DHCP stanza takes no address or gateway directives.
DNS storage follows the reassembled DHCP option bytes. The legacy native status
returns its first page. `TU_NET_DHCP4_SHOW_DNS` reads additional pages using the
same interface, attachment and exact configuration generation. `ip dhcp show`
collects all pages before printing, so it cannot mix old and new leases.

### Lease processing on the link owner

NIC queue group zero runs each link's client. Bootstrap broadcasts, renewals
and releases use its protected NIC TX slots and retain ordinary completion
accounting. Ingress checks the exact attachment, destination MAC, IPv4 and
UDP framing, and client transaction identity. Renewal uses the link path
observed in the last accepted ACK. Rebinding broadcasts when renewal fails.

Initial ACKs undergo three ARP probes and a quiet interval before publication.
The owner announces the new address and declines and relinquishes it if it
detects a conflict. Discovery retries are bounded by backoff, and each lease
expires independently. Fresh service incarnations discover again using the
interface MAC as the client identifier. The service keeps lease state in memory.

The dispatcher validates lease addresses, routes and MTU against the admitted
link, then installs the lease and its DNS contribution at the configuration
barrier. Static records and other links' leases retain their own lifetimes.
`TU_NET_SNAPSHOT` displays effective records with `TUNIX_NET_LEARNED` on learned
addresses and routes. Use `TU_NET_CONFIG_SNAPSHOT` as input to static edits.

Expiry, release, NAK and conflict can withdraw the lease even while sockets
hold its address. The barrier retires real NIC TX completions, withdraws bound
UDP/TCP lookups, and wakes blocked calls with EADDRNOTAVAIL. Already offered
receives and accepts finish through their usual commit/cancel path. Wildcard
sockets continue to use available addresses.

The current client learns the subnet mask, routers or classless routes, MTU,
DNS servers and lease timers. Configure search domains through static DNS policy.

### DHCP qualification

`make test-network-dhcp4` exercises framing, identity, backpressure, conflict
and deadline handling. `test-network-dhcp4-live` and its UEFI variant run
acquisition, renewal, release, reacquisition and hostname downloads through QEMU
NAT. `test-network-dhcp4-expiry` uses a separate Ethernet peer with a short lease
and withheld ACKs. It checks learned DNS, renewal and rebinding frames,
publication and withdrawal of 24 classless routes and failure of an in-flight
TCP connect.

The BIOS/AMD and UEFI/Intel NAT runs on Ryzen KVM verified the DHCP exchanges
in packet captures and an 8 MiB hostname download on ext2. The UEFI run used
full kernel and userspace LTO. The short-lease fixture verified EADDRNOTAVAIL
from the blocked TCP connect at expiry.

The implementation follows [RFC 2131](https://www.rfc-editor.org/rfc/rfc2131),
[RFC 2132](https://www.rfc-editor.org/rfc/rfc2132),
[RFC 3396](https://www.rfc-editor.org/rfc/rfc3396) and
[RFC 3442](https://www.rfc-editor.org/rfc/rfc3442) and the probing
intervals in [RFC 5227](https://www.rfc-editor.org/rfc/rfc5227). The
[dhcpcd 10.3.0 DHCP client](https://github.com/NetworkConfiguration/dhcpcd/blob/385ff246cbdbd1627582999f7705bf9ef2ad0d7d/src/dhcp.c)
served as a reference for option concatenation, classless routes and lease
timers. The code is written for Tunix.

## Persistent policy and commands

Fresh disk roots normally contain an automatic loopback stanza and a commented
static example. `make demo` defaults to QEMU NAT and puts the default NIC in
DHCP mode. QEMU normally supplies 10.0.2.15/24, gateway 10.0.2.2 and DNS 10.0.2.3.
`DEMO_DHCP=0` generates the same addresses as static policy. Ordinary NAT
root builds use static policy unless `ROOT_NETWORK_DHCP=1`. An isolated
backend or omitted NIC retains loopback-only policy. Physical links
remain down until selected by configuration. Existing roots retain their
configuration; live edits never rewrite it. Missing configuration leaves loopback
available, while parse/application failures are reported before shell startup.

Physical names are `en` followed by the twelve hexadecimal MAC digits, for example
`en525400123456`; duplicate admitted MACs refuse startup. These names identify the
current reviewed device inventory, not permanent hardware identity or authority.
A replacement card with another MAC must be configured explicitly. `lo` is loopback.

```text
auto lo en525400123456
iface lo inet loopback
iface en525400123456 inet static
    address 192.168.1.10/24
    address 192.168.1.11/24
    gateway 192.168.1.1
```

`address` accepts a CIDR prefix or a following `netmask`. Repeated addresses preserve
primary/secondary ordering. The parser grows its file buffer and stanza storage
as it reads and validates the full policy before applying changes. IPv4 and IPv6
address lists grow with the file. The installed tools submit atomic replacements
as sealed record vectors. Live inspection is paged. Shell hooks, includes and unsupported directives fail.

- `ifquery [--interfaces FILE] [--list|--json] [--auto] [NAME]` inspects persistent policy.
- `ifup|ifdown [--interfaces FILE] NAME|-a` applies selected or automatic stanzas in
  one generation. Down preserves stored addresses/routes while disabling them.
- `ip [-j|--json] link|addr|route|neigh [show]` inspects live configuration/counters.
- `ip link set NAME up|down` changes administrative state.
- `ip addr add|del ADDRESS/PREFIX dev NAME` maintains the address and connected route.
- `ip route add|del PREFIX|default [via GATEWAY] dev NAME [metric N]` edits routes.
- `ip neigh flush` clears all admitted owner caches; learned neighbors are not policy.

All commands are installed in both embedded recovery and fresh disk roots. This is
a native `ip` subset, not an iproute2 command-line compatibility promise. On-link
source selection and strong-host receive rules are in [Internet layer](network-internet.md).

## Native authority and transaction contract

`<tunix/network_management.h>` exposes versioned copied records and
`tunix_network_management_open` / `tunix_network_management`. An administrative FD
retains an exact provider incarnation; names, interface IDs and attachment generations
never grant access. Socket use, NIC DMA authority and administrative rights remain separate.

Opening requires a selected live network context and non-confined execution.
Inspect is available to ordinary users; configure additionally requires effective
UID zero. FDs start CLOEXEC. A holder can explicitly delegate an existing FD, including
into confinement or another credential context, and attenuate it with normal FD
rights. READ is required for queries; mutation also requires WRITE and the original
configure grant. These are capability checks, not repeated UID checks. Dead-provider
handles fail and cannot reconnect to a replacement service.

| Management operation | Scope and consistency |
| --- | --- |
| `SNAPSHOT` | Pages through links, addresses and routes at one nonrecycled configuration generation. Resume with the returned cursor and generation until the cursor is zero. Counters are sampled per page. |
| `CONFIG_DUMP` | Pages through static IPv4 records at the same generation. |
| `tunix_network_replace_vector` | Replaces the entire static IPv4 policy or one IPv6 link's manual address set and DHCP mode. Supply the observed generation. A stale generation or attachment stamp returns `EAGAIN`. |
| Inline `CONFIG_SNAPSHOT` and `REPLACE` | Available to one-page clients. |

Before coordinating owners, the IPv4 validator checks immutable link
properties, reserved fields and route relationships.

The vector backing is a nonresizable Tunix shared object with a write seal.
The kernel checks management and mapping rights, then maps the required
prefix read-only into the exact provider's address space. It prefaults the
pages before delivering the request. The provider borrows the mapping only
until it replies.

The kernel drops a completed request's mapping. If the
provider times out, the broker retires that incarnation and the mapping may
remain until its address space exits. No application pointer crosses into the
provider. Vector size uses the existing shared-memory resource budgets
(16 MiB per real UID and 64 MiB system-wide).

Live interface, address and route storage and DHCP lease composition grow
independently. Route readers share immutable snapshots. Configuration
preparation funds stable per-source fragment ID history before publication.

### Publishing configuration across owners

Controlled network launch accepts the original inline request or a version 2
descriptor vector. The kernel copies the vector, validates each supervisor
scope and rejects duplicate PCI device identities before publishing the child.
The child receives contiguous, mandatory close-on-exec descriptors starting at
FD 6. The service allocates per-interface state from that count and sizes
workers using the requested socket owners and negotiated NIC queue groups.
Interfaces beyond the combined shared-wait word budget use socket readiness
hints. The management envelope and protocol resource budgets still apply.

Owners pause only at callback boundaries. The dispatcher checks bound UDP/TCP sockets
and pending TCP handshakes: disabling their local address or moving it to another
attachment returns EBUSY. Wildcard
listeners alone do not pin every address. Close sockets or allow handshakes to retire
before retrying. Wildcard sockets and existing direct mappings otherwise survive
configuration changes; route loss produces normal no-route/backpressure behavior.

After successful preparation, all owners discard unsent cross-owner/Internet packets
and consume actual NIC TX terminal completions before acknowledging quiescence. UDP
may lose these queued packets; TCP retains its connection state and retransmits.
Only then are private sealed route snapshots installed on every owner and the new
generation exposed. ARP, fragment and PMTU caches reset. Packet processing never takes
a global configuration lock. Administrative inspection briefly pauses owners too;
this bounded control-plane cost is not a line-rate statistics API.

Preparation errors leave the old generation intact. An unprovable TX fence or failed
owner rendezvous stops the provider, retaining normal driver quarantine guarantees.
Time alone is never a DMA fence. A timeout, interrupted request or failed result copy
may have an unknown outcome: inspect current state rather than blindly replaying a
mutation. Tools do not automatically retry replacements.

Link RX/TX counters count validated successful driver completions, summed across queue
owners, not replicated protocol callbacks or proof of remote delivery. Neighbor pages
report per-owner caches (the record's `metric` identifies the owner); successive pages
are live observations and may change as traffic runs. They are not a retained global
snapshot. JSON includes the configuration generation and recovery quiet time.

## IPv4 ID history and recovery

A worker retains up to 128 domain/source-address ID histories. Re-adding an
address before its retirement interval completes resumes issuance from its old
history. Configuration may reclaim an unpublished source after proving TX
retirement and waiting the full fragment lifetime. Capacity exhaustion refuses
new sources. ID partitions use the fixed logical worker count, independent of
a NIC's queue count.

Cold boot and provider restart wait 120 seconds before emitting non-atomic physical
IPv4 datagrams. The interval starts only after all exclusive NIC queue groups have
been admitted: a reusable old group has retired its TX, or driver loss has triggered
protected device retirement before a replacement grant. Failure to prove that state
refuses startup.

No keeper service or private state file substitutes for this proof.
ARP, atomic DF IPv4 and local loopback bypass this ID-specific delay. Each pair
of owners has separate output lanes for fragmentable physical IPv4 datagrams,
other datagrams and TCP. Queries on the resolver's DF lane can progress even
while a different socket is waiting for an ID. Pending output arms an explicit
recovery deadline, so expiration does not require unrelated traffic.
Queries expose `quiet_remaining_ns`. Normal partition wrap independently requires
whole-egress retirement plus another 120 seconds before ID reuse.

Only the isolated, drained-peer `NIC_MULTI_TEST` fixture shortens startup delay to zero;
it still requires the queue-retirement fence. Production and benchmark builds retain
the full delay. Fixture protocol results must not be described as production recovery
qualification. Existing sockets and shared mappings never resume across provider loss.

## Validation

`test-network-configuration`, `test-network-interfaces`, `test-network-ifquery`,
`test-network-id-history` and TCP server tests cover transactional parsing, immutable
identity, capacity, retained history, exact timer boundaries and pending handshakes.
`test-network-internet-live[-uefi]` adds real administrative FDs, attenuation,
confinement, nonroot refusal, stale generations, alias/busy removal, repeated owner
barriers, installed `ip` execution and stale handles after service retirement.

`test-busybox-default` exercises a zero-NIC shell and live loopback edits.
`test-busybox-root[-uefi]` runs the installed `ifquery`, `ifup`, `ifdown` and `ip`.
`test-network-configuration-root` additionally observes the real production recovery
interval expire; it takes about two minutes. That test proves startup/reporting and
clock progression, not external packet delivery. Protocol wire behavior and ID boundary
refusals have separate host/live fixtures. Run both IOMMUs and BIOS/UEFI sequentially,
plus service wait profiles after lifetime changes. Virtual results do not qualify a
physical NIC or promise throughput; see [measurements](network-benchmark.md).
