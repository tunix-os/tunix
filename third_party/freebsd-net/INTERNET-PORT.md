# Native Internet adaptation ledger

Reference revision: `646a485c3b2f08906b3a75da656da3466438e758` (FreeBSD stable/15).
The exact, unmodified sources and hashes remain in `sources.json`. Native files
are under `userspace/services/network/internet/`; they do not compile against
foreign kernel headers. Original notices are retained in the adapted ICMP and
reassembly headers as well as the reference tree.

| Reference | Native implementation | Preserved rules and deliberate differences |
| --- | --- | --- |
| `ip_input.c` | `wire.hpp`, `Owner::receive` | Version/header/checksum/total-length checks, Ethernet padding trim, loopback-on-wire rejection. Native strong-host ingress, no forwarding/offload; private immutable byte views replace mbufs. |
| `if_ether.c` | `neighbor.hpp`, ARP paths in `owner.hpp` | Fixed Ethernet/IPv4 address format, pending resolution, retries, cache expiration and retained output. Native per-attachment confinement replaces lltable/ifaddr locks. Only solicited replies or requests for the local address learn entries; no unsolicited replacement/gratuitous learning. |
| `ip_reass.c` | `reassembly.hpp` | Key includes source/destination/protocol/ID, fixed expiry, first-header retention, final extent and contiguous completion checks, CE preservation and Not-ECT conflicts. Native key additionally includes domain/interface/generation. Demand-funded payload pages with presence bitmaps replace sorted mbuf chains; all overlaps poison the key until expiry rather than trimming overlapping segments. |
| `ip_icmp.c` | ICMP paths in `owner.hpp` | Echo reflection, checksum and quote validation, no errors in response to errors or noninitial fragments/L2 group packets; copied error metadata. Native bounded per-owner rate limit, recent-output correlation and expiring PMTU cache replace kernel transport callbacks and routing cache mutation. |
| `ip_output.c` | `Owner::transmit` | DF/MTU handling, aligned nonfinal fragments, offsets/MF, copy-bit options on later fragments and fresh header checksums. Stage output incrementally under backpressure and advance the offset only after queueing a frame. |

These are native adaptations of the selected protocol workflows, not a mechanically
compiled FreeBSD stack. Byte decoding, route snapshots, budgeted fragment storage, owner
execution and transport glue are Tunix implementations. Tests qualify the changed
execution model independently; they do not establish full FreeBSD feature parity.
No locks were replaced with no-op compatibility macros. The N4 UDP path is qualified; TCP remains N5.

Source routing is disabled with Destination Unreachable/source-route-failed;
unknown well-framed options are ignored. RR and Timestamp framing/pointers are
validated; echo replies update/preserve these options. Timestamp values use the
non-UTC high bit because the Internet owner receives a monotonic clock. This
restricted source-route policy follows FreeBSD's disabled-by-default source-route
[controls](https://github.com/freebsd/freebsd-src/blob/646a485c3b2f08906b3a75da656da3466438e758/sys/netinet/ip_options.c), not a
claim to implement every legacy RFC 1122 optional/application interface.

The fixed profile bounds, lifecycle contract and test commands are documented in
`docs/network-internet.md`. The host peer uses independently encoded RFC packets,
not production checksum/parser helpers. N3 is functional qualification only;
physical NICs, RSS scaling and throughput remain later stages. N4 socket
qualification is documented separately in `docs/network-udp.md`.

## N4 UDP input foundation

`userspace/services/network/udp/wire.hpp` adapts the fixed header, destination-port,
length-trimming and optional IPv4-checksum path of `udp_usrreq.c::udp_input` at the
same pinned revision, retaining its notices. Native pseudoheader construction
avoids temporary mutation of mbuf/IP headers. No checksum offload, UDP-Lite or
multicast branches are imported. `bindings.hpp`, `delivery.hpp` and `endpoint.hpp`
are native ownership/storage implementations. N4 socket-broker and live UDP
qualification are documented in `docs/network-udp.md`; primitive tests alone do
not establish application connectivity. N5 provenance is tracked in TCP-PORT.md.
