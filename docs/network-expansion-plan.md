# Network expansion follow-up

The runtime, DNS, DHCPv4, IPv6 and DHCPv6 implementation stages are complete.
Their contracts and validation belong in the normal documentation:

- [Runtime ownership and scheduling](network-runtime.md), with
  [live/persistent tuning](runtime-tuning.md).
- [DNS](network-dns.md), [libc address lookup](network-addresses.md) and
  [interface configuration](network-configuration.md).
- [IPv6 and DHCPv6](network-ipv6.md), [TCP](network-tcp.md),
  [UDP](network-udp.md) and [direct socket dispatch](network-direct.md).
- [Measurements](network-benchmark.md) and [HTTP downloads](httpget.md).

This implementation note is excluded from Doxygen. Do not duplicate completed
stage-by-stage instructions here.

## Remaining follow-up

- Extend physical IPv6 qualification beyond the initial N100/Realtek LAN run
  and DUID-restricted DHCPv6 responder. Exercise production DHCPv6 servers,
  additional NICs/platforms, link loss and multicast filtering; the N100
  qualification is documented in n100-hardware.md.
- Measure scaling at higher logical owner counts before expanding the bounded
  startup topology. The producer/destination mesh grows quadratically; measure
  queue bytes, empty scans, handoffs and timer lateness before selecting sparse
  lanes or another inbox design. Live owner resizing/migration is separate work.
- Add detailed queue-age telemetry and narrow administrative rendezvous where
  measured pauses justify it. A protocol module need not own a dedicated thread;
  retain scheduler-managed placement and allocation-free packet callbacks.
- Broader endpoint policy can add full RFC 6724 ordering/Happy Eyeballs, opaque
  stable/privacy interface identifiers, dual-stack mapped sockets, application
  multicast subscriptions and additional socket options. Reject unsupported
  requests explicitly until their authority/lifetime contracts are implemented.
- Forwarding, DHCPv6 prefix delegation, NAT66, IPsec, DNSSEC, encrypted DNS,
  mDNS/LLMNR and server roles remain outside this initial endpoint-stack scope.

## Reference policy

FreeBSD stable/15 is pinned at
`646a485c3b2f08906b3a75da656da3466438e758`. Preserve exact hashes, licenses and
adaptation ledgers when incorporating upstream code. Existing protocol documents
link the applicable IETF standards, including RFC 9915 for DHCPv6.
