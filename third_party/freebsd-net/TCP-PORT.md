# N5 native TCP adaptation ledger

Reference: FreeBSD stable/15 revision
`646a485c3b2f08906b3a75da656da3466438e758`. Unmodified reference sources and hashes
remain in `sources.json`; do not substitute a moving branch tip.

| Reference boundary | Native implementation | Preserved behavior and differences |
| --- | --- | --- |
| `tcp_input.c::tcp_input` fixed-header/checksum admission | `userspace/services/network/tcp/wire.hpp::decode` | Mandatory IPv4 pseudoheader checksum, header offset/length bounds. Native immutable byte views replace mbuf pulls and temporary IP-header mutation. No local/offload checksum exemption. IPv4 admission/reassembly precedes this call. |
| `tcp_input.c::tcp_dooptions` | `wire.hpp::options` | SYN-only MSS/scale/SACK-permitted, scale clamping, timestamps, non-SYN SACK blocks, ignored unknown/wrong-sized known options, malformed-tail termination and last recognized duplicate. Fixed metadata replaces borrowed SACK pointers; no signature or Fast Open integration. |
| Sequence-space comparisons used throughout `tcp_input.c` | `sequence.hpp` | Native unsigned modular comparisons with an explicit less-than-half-space precondition. The ambiguous half-cycle distance is unordered rather than relying on implementation-defined signed conversion. |

The adapted wire header retains the complete upstream BSD notice. Typed output,
sequence helpers and ownership interfaces are Tunix implementations. The parser
only decodes SACK ranges; it does not validate them against a live send window or
provide a scoreboard. No foreign locking primitive is stubbed out.

## State, buffering and broker boundaries

| Reference boundary | Native implementation | Preserved behavior and differences |
| --- | --- | --- |
| `tcp_input.c` synchronized input and close transitions | `tcp/connection.hpp` | SYN_SENT/SYN_RECEIVED, ACK/window admission, exact-sequence reset/challenge policy, FIN/half-close/simultaneous close, timestamp negotiation and PAWS. One owning worker replaces PCB/socket lock interleaving; full upstream notice retained. Urgent/OOB, ECN, Fast Open and authentication remain unsupported. |
| `tcp_xmit_timer` and `cc/cc_newreno.c` | `tcp/recovery.hpp` | RTT smoothing/variance, bounded backoff, byte-counted growth, duplicate-ACK and partial-ACK recovery. Original notices retained. Nanoseconds replace kernel ticks; alternative congestion modules and HyStart/ECN are not enabled. |
| `tcp_reass`, retained retransmission mbufs and SACK ownership | `tcp/buffer.hpp` | A retained send ring and pooled receive chunks/bitmaps replace allocated mbuf/reassembly/hole lists. First-accepted overlap policy, FIN behind holes, cumulative-ACK-only send reclamation. Validated SACK hints guide NewReno retransmission; RTO clears hints for reneging. This is not the imported full RFC 6675 pipe/loss scoreboard or DSACK implementation. |
| `tcp_timer.c`, `tcp_timewait.c` | `tcp/connection.hpp` owner deadlines | RTO, persist, optional keepalive, handshake/orphan/TIME_WAIT expiry. Inline owner scans replace callback nodes; destruction cannot race a timer callback. FD retirement retains a bounded full connection until protocol retirement, rather than compacting to a separate TIME_WAIT object. |
| `tcp_syncache.c` admission/expansion boundary | `tcp/syncache.hpp`, `tcp/server.hpp` | Native prepaid half-open cache, per-listener backlog credit, duplicate SYN coalescing, unpredictable ISS, validated final ACK and transactional expansion. Full admission drops SYNs; SYN cookies and secret-rollover machinery are not enabled. |
| `tcp_usrreq.c` / BSD socket behavior | `tcp/server.hpp`, kernel socket broker and libc | Native owner commands, retained stream buffers, nonblocking readiness and kernel FD/credential authority. Read/accept/error offers commit only after checked copyout/publication. Accepted children stay on their owner and survive listener close. |

No foreign lock has been replaced by a no-op. Packet lanes carry owned immutable
pins and nonrecycled IDs; the consumer checks current tuple publication. Neither
a TX completion nor a SACK frees retransmission storage. Fixed per-owner socket,
SYN-cache and funded receive capacity replace fallible per-segment allocation.

Host parser, virtual-clock and broker tests pass, as do live copied-FD and
independent loss/reorder tests. Linux and pinned FreeBSD OS peers and all eight
BIOS/UEFI/IOMMU profiles pass; see `docs/network-tcp.md` for coverage and limits.


The ACK/window adaptation in `tcp/connection.hpp` also uses the reviewed
`tcp_input.c` delayed-ACK predicate and `tcp_output.c` nonshrinking/SWS window
selection and substantial-update rules. Owner-local nanosecond deadlines replace
TT_DELACK callbacks; native runtime controls apply through owner checkpoints.
See `docs/tcp-ack.md` for the implemented policy and comparisons. The original
BSD-3-Clause notices in the connection adaptation cover these source files.

## Receive storage, scaling and autosizing

`tcp/receive_policy.hpp` adapts the ceiling-based `request_r_scale` loop from
`tcp_usrreq.c` (around line 1498). `tcp/connection.hpp` now separates byte credit
from the encoded window, keeps SYN fields unscaled and emits the frozen local
scale independently of the peer's scale. `tcp/syncache.hpp` snapshots local
initial credit and ceiling alongside the original peer offer, preserving both
through duplicate SYNs and promotion. The original BSD notices are retained.

Unlike `tcp_output.c`'s upward rounding, the native encoder rounds down within
funded byte credit. Sub-quantum edge retraction is permitted by RFC 7323 section
2.4; the owner retains the maximum previously advertised edge so those bytes
remain acceptable. This avoids promising unfunded rounding slack. Window-update
thresholds compare decoded byte credit, not raw 16-bit fields.

`tcp/receive_pool.hpp` and `tcp/receive_storage.hpp` are native storage mechanisms,
not imported sockbuf/mbuf/UMA implementations. They supply service-wide charging,
owner caches, refill mailboxes and pointer-only growth of a segmented ring.
The normal runtime uses pooled receive storage with automatic growth. SYN-cache
reservations fund raw SYN windows before output, survive retries and transfer to
promoted connections. The scheduler-managed refiller allocates only outside
packet owners and joins before pool destruction. Public socket settings and
provider-scoped controls retain existing kernel authority.

`tcp/receive_autotune.hpp` adapts `tcp_input.c::tcp_autorcvbuf` and the interval
arming in `tcp_output.c` around line 853. Nanosecond owner clocks replace ticks;
ordered accepted bytes replace mbuf lengths. The 3/8 threshold, half-SRTT interval
and 1.5x growth recommendation are preserved. Tunix requires reader progress
(the upstream TODO), funds recommendations asynchronously and does not grow from
unknown RTT. Active/passive handshake sampling excludes retransmissions through
Karn's rule. The original BSD notice is retained in the adaptation.

`tcp/receive_bitmap.hpp` is native word scanning, using checked partial-word
loads, bit scans and popcounts. Batched absent spans preserve the existing overlap
policy while avoiding a chunk-index division for every reassembled byte. See
`docs/network-tcp.md` for supported policy, controls and validation.
