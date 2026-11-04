# Upstream baseline review (2026-11-04)

This is a source-selection review for the pinned stable/15 snapshot, not a full
security audit or a claim that unported code is safe under a new runtime. Review
new advisories and source changes again before enabling live packet processing.

| Notice | Initial-port disposition |
| --- | --- |
| [SA-26:06.tcp](https://www.freebsd.org/security/advisories/FreeBSD-SA-26:06.tcp.asc) | Relevant challenge-ACK mbuf leak. Pinned tcp_send_challenge_ack frees the suppressed packet. GitHub upstream compare confirms fix 1fddb5435315ca44c96960b16bdda8338afd15a1 is an ancestor of the pin (ahead 4171, behind 0). Add rate-limit/pool recovery regression. |
| [SA-25:09.netinet](https://www.freebsd.org/security/advisories/FreeBSD-SA-25:09.netinet.asc) | Connected UDP must not receive arbitrary-peer traffic through load-balancing groups. Fix ef159100ec2b73c22caccc00555bae4c3cbc0ea1 is an ancestor (ahead 6286, behind 0). SO_REUSEPORT_LB is not exposed initially; preserve connected-peer filtering and test it independently. |
| [EN-26:27.tcp](https://www.freebsd.org/security/advisories/FreeBSD-EN-26:27.tcp.asc) | Relevant timer precision overflow. Pinned tcp_timer_next skips SBT_MAX entries before addition; tcp_timer_enter clears fired precision. Native timers must avoid sentinel arithmetic, use checked conversion and test cancelled/maximum deadlines. |
| [SA-26:43.tcp](https://www.freebsd.org/security/advisories/FreeBSD-SA-26:43.tcp.asc) | RACK option-handler UAF; RACK and live stack switching are not imported. Native options still need revalidation after dropping state ownership. |
| [SA-26:70.tcp](https://www.freebsd.org/security/advisories/FreeBSD-SA-26:70.tcp.asc) | RACK measurement-array overflow; excluded code. Check native allocation counts and byte products. |
| [SA-26:69.udp](https://www.freebsd.org/security/advisories/FreeBSD-SA-26:69.udp.asc) | IPv6 jail loopback restriction bypass; IPv6/jail paths excluded. Native scope checks are mandatory for UDP as well as TCP. |
| [SA-26:05.route](https://www.freebsd.org/security/advisories/FreeBSD-SA-26:05.route.asc) | Foreign routing-socket sockaddr serialization overflow; routing sockets are not imported. Native management uses exact typed lengths, not foreign sockaddr length fields. |
| [EN-24:04.ip](https://www.freebsd.org/security/advisories/FreeBSD-EN-24:04.ip.asc) | FreeBSD 14.0 bind lookup/removal race. Native sharded lookup must reject closing objects and pin before dropping publication lock; include bind/remove race tests. |
| [EN-25:14.route](https://www.freebsd.org/security/advisories/FreeBSD-EN-25:14.route.asc) | route(8) output buffering in 14.x; utility not imported. No protocol-source change needed. |

Reviewed the official [advisory index](https://www.freebsd.org/security/advisories/)
and [errata index](https://www.freebsd.org/security/notices/), following the relevant
recent TCP/UDP/route entries and older IPv4 bind entry above. Exclusions are scoped
to the selected feature set, not blanket statements about a whole FreeBSD release.
The two ancestry checks used the upstream freebsd/freebsd-src GitHub compare API;
source evidence for the timer and ACK paths is retained in the pinned snapshot.
No floating branch update, patch application or source modification was made.

Port review must also preserve resource bounds: SACK holes, SYN cache, fragment
queues, socket buffers, retransmission backing and pending ARP packets all need
failure paths that release owned storage exactly once. Existing upstream tests or
fixes do not qualify a changed allocator, thread model or capability boundary.
