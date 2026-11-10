# DNS resolver foundations

DNS is being added to `network-srv`; hostname resolution through libc is not yet
implemented. The current code is the allocation-free wire layer and owner-local transaction
engine in `userspace/services/network/resolver/`. Tunix UDP/TCP transport adapters,
cache selection, configuration and application IPC are the next integration stages. See the private implementation plan for pending work.

## Names and packet views

`Name` stores canonical uncompressed DNS wire bytes, including label lengths and
the final root byte. ASCII case is folded; opaque label bytes remain distinct.
A dot or NUL inside a wire label cannot masquerade as a text separator/terminator.
`parse` accepts ASCII host-style labels (including A-labels), root and one trailing
dot; it does not perform Unicode conversion or escaped-name input parsing.
`decode` accepts compressed names with checked packet bounds, a 255-byte expanded
wire limit and at most 128 compression-pointer hops. Unsupported extended labels,
cycles, out-of-range targets and truncated tails fail without modifying output.
These are private implementation contracts, not a public resolver ABI.

`query` encodes one recursive IN A/AAAA/CNAME/PTR question. It optionally advertises
version-zero EDNS with a default 1232-byte UDP payload limit; zero disables EDNS.
The caller supplies transaction ID/entropy and retains the exact question for
matching. Buffer/type checks precede mutation.

`Response::parse` verifies header, ID and exact canonical IN question, then checks
whole-message RR framing. A matching UDP TC response requests a separate TCP
attempt rather than publishing partial answers. Truncated/unrelated/malformed,
capacity and unsupported-version outcomes are distinct; none are cached answers.
The first profile admits 256 records and rejects trailing bytes outside records.
The transaction layer treats a matched questionless FORMERR as an error hint,
never as an answer. Other questionless responses do not publish results.

A `Records` iterator yields checked owner/type/class/TTL/RDATA views by answer,
authority and additional section. It borrows the complete packet because RDATA
compression pointers may refer outside their RR. Consume it before releasing the
packet, or retain an immutable packet reference across an asynchronous boundary.
Do not share mutable packet backing with another owner.

Known IN A/AAAA lengths, CNAME/PTR name extents, SOA layout and EDNS option extents
are checked. `soa_ttl` computes the negative-TTL bound, including the received-TTL
high-bit rule. Selecting an applicable SOA/alias chain or deciding whether a result
is positive, NODATA or NXDOMAIN belongs to the future semantic/cache layer.
Raw record presence, AA and AD flags confer no authority or validation status.
Transport must independently match the upstream server/source port; parser
question/ID matching is not cryptographic authentication.

`TcpFrame` handles the two-byte TCP message-length prefix across arbitrary receive
splits and leaves coalesced next-message bytes unconsumed. Scratch storage belongs
to the caller; a complete borrowed message remains stable until explicit release.
Oversized/invalid framing is terminal for that reader, rather than resynchronizing
on attacker-controlled payload bytes. Partial-frame EOF is distinguishable from
a clean boundary or a completed message. This is framing support, not an active
TCP connection or retry state machine.

## Asynchronous transactions

`Transaction` owns one immutable question, up to eight IPv4 server identities,
retry policy and absolute deadline. It is confined to one logical owner; it does
not create a thread or call libc sockets. `begin` only admits values. `drive`
performs at most one nonblocking backend submission per turn. Zero from
`next_deadline` means runnable local work; idle/done returns `UINT64_MAX`.
The enclosing owner supplies monotonic nanoseconds and a CSPRNG for IDs/jitter.
Server link/generation constraints are values to revalidate, not capabilities.

Attempts have a caller-supplied nonrecycled request ID plus a nonwrapping serial.
Callbacks must route through the exact owner/provider incarnation and match that
attempt, transport and server (including scope), then the wire ID/question. A late
callback from a cancelled or previous attempt is inert, even if wire IDs collide.
The backend independently reserves source ports and validates actual endpoints;
private callback identity cannot substitute for checking received packets.

Retries visit servers in order, then repeat with capped exponential delay and
randomized jitter. A valid UDP TC response retries TCP on the same server; TC on
TCP fails over rather than looping. Matched FORMERR/BADVERS or unsupported EDNS
version retries without EDNS once per upstream. A strict questionless FORMERR may
trigger that downgrade after endpoint/ID matching; it never yields cacheable data.
With EDNS already disabled it triggers failover. SERVFAIL/REFUSED and other
nonterminal error replies fail over; valid NOERROR/NXDOMAIN messages go to the
semantic completion layer. `Resolution::answer` means a validated message, not a
positive address or permission to cache every record it contains.

`RetryPolicy` parameters are snapshotted on admission. Private defaults are a
5-second total deadline, 500-ms initial retry, 2-second retry cap (including up to
25% jitter), three rounds, 10-ms backpressure retry and 1232-byte EDNS payload.
The effective deadline includes queue/backpressure/connect/read time and is never
reset by retry. A caller can impose an earlier deadline. Near-overflow arithmetic
saturates below the no-deadline sentinel. These parameters are not yet registered
as live DNS sysctls: that requires the service configuration/admission adapter.
They do not affect active sockets or existing network controls.

The backend must copy borrowed query bytes before accepting. Accepted attempts
receive exactly one logical `stop`; rejected/backpressured submissions retain no
query pointers or handles. Stop does not prove DMA/socket retirement: the backend
owns that cleanup independently, and late events use values rather than object
pointers. Completion consumes borrowed response views before stop can retire RX
storage. Callbacks must not reenter/destroy the transaction before its calling
method returns, and completion capacity must be reserved before admission.

Backpressure retains the prepared attempt/ID and arms a bounded deadline rather
than spinning. A matching writable notification permits earlier retry. Cancellation
and shutdown publish one terminal completion and retire any accepted attempt.
The caller must stop/cancel before destroying an active object. Future coalescing
must cancel the wire transaction only when its final interested waiter leaves;
one client's cancellation must not cancel other clients' shared lookup.

## Source and qualification

The layer adapts selected FreeBSD stable/15 libc nameser/resolver routines at the
same exact revision as the existing TCP/IP references. Original notices remain
in native files; `third_party/freebsd-net/DNS-PORT.md` records boundaries and
changes. Source auditing covers all four new references.

`make test-network-dns-wire` runs ASan/UBSan against the production headers with
independently encoded messages, name/record limits, compressed CNAME/SOA records,
EDNS/RCODE/error cases, TCP split/coalescing/lifetime cases, deterministic hostile
mutations and real guard pages.
The same source is compiled freestanding and executed by `make test-userspace`.
`make test-network-dns-transactions` tests the production state machine with
explicit clocks, admission failure, frozen policy, ID collisions, stale/wrong
callbacks, server order, EDNS error variants, TCP failure, pressure, cancellation
and deadline saturation. The same test source runs in native userspace.

`make test-network-dns-peer` uses a host-only nonblocking socket adapter against
independent loopback UDP/TCP peers. It checks ordinary answers, EDNS downgrade,
truncation/TCP framing, old IDs, malformed packets, partial TCP EOF, failover,
NXDOMAIN and retry exhaustion with exact accepted-attempt retirement. This is
real host I/O, not Tunix driver/transport or Internet DNS qualification. No external
DNS server or LAN configuration is used.

Native `test-userspace`, host ASan/UBSan, source auditing and Doxygen pass for
these foundations. Hostname downloads, native DNS interoperability, service
configuration, caching and libc integration remain pending. Numeric libc behavior
is unchanged.
