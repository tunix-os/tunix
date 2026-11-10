# DNS resolver foundations

DNS is being added to `network-srv`; hostname resolution through libc is not yet
implemented. The current production code is the allocation-free wire layer in
`userspace/services/network/resolver/`. Transaction ownership, UDP/TCP transport,
retry/cancellation, cache selection, configuration and application IPC are the
next integration stages. See the private implementation plan for pending work.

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
Questionless error-reply handling remains transaction-layer work.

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
This validates wire foundations, not functioning hostname downloads or live DNS
interoperability. Numeric libc behavior remains unchanged.
