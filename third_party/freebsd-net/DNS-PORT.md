# DNS source review and native adaptation

Reference revision: FreeBSD stable/15
`646a485c3b2f08906b3a75da656da3466438e758`, matching the existing network source pin.
`sources.json` records exact bytes/hashes of the unmodified nameser/resolver/getaddrinfo files.
They are reference material, not a foreign resolver linked into Tunix.

| Upstream file | Native use |
| --- | --- |
| `lib/libc/nameser/ns_name.c` | `resolver/name.hpp` adapts compressed-name traversal and ASCII canonicalization from `ns_name_unpack2` / `ns_name_ntol` |
| `lib/libc/nameser/ns_parse.c` | `resolver/wire.hpp` adapts section walking, RR field extents and whole-message validation from `ns_initparse` / `ns_parserr` |
| `lib/libc/resolv/res_mkquery.c` | `resolver/wire.hpp` adapts ordinary recursive IN question/header construction; native builder emits one optional version-zero OPT record |
| `lib/libc/net/getaddrinfo.c` | `resolver/answer.hpp` adapts getanswer canonical-owner filtering into order-independent, owning selection; no NSS/RPC/foreign libc globals are imported |
| `lib/libc/resolv/res_send.c` | `resolver/transaction.hpp` adapts server/retry iteration, EDNS rejection and UDP truncation fallback; blocking socket/eventlib execution is replaced by explicit owner turns |

Native name/parsing/transaction headers retain the applicable ISC, BSD and DEC notices.
`dependencies.json` classifies additional direct includes. None of the libc
namespace/build wrappers, eventlib, kqueue, legacy STREAMS or resolver-global
state is implemented through no-op compatibility aliases. Networking remains
owner-confined and asynchronous; these files do not add a blocking self-RPC path.

Deliberate changes:

- Names are owning values in canonical uncompressed wire form. Label boundaries,
  opaque label bytes and embedded label NULs survive decoding; there is no text
  flattening that could confuse DNS equality or a future cache key.
- Query presentation accepts ASCII host-style labels and an optional terminal
  dot. International names must arrive as ASCII A-labels; Unicode/IDNA conversion
  and escaped presentation input are not implemented.
- Decoders use offsets and checked extents rather than unchecked pointer advances.
  Failed decodes preserve destination values/cursors. Names have the standard
  255-octet wire ceiling, plus an explicit 128-pointer-hop CPU-work ceiling.
  Historic extended/bitstring label types are rejected.
- The first envelope profile requires one matching IN question. UDP TC is honored
  only after identity matching; incomplete truncated RRs are not consumed as an
  answer. Matching the upstream endpoint/source port remains a transport duty.
  The transaction layer accepts strict endpoint/ID-matched questionless FORMERR
  only as an EDNS rejection/failover hint, never as a cacheable answer.
- Record iterators borrow immutable message backing. Framing validation is
  separate from CNAME/negative-answer/cache semantics; merely appearing in an
  additional section does not make an address eligible for caching.
- Whole-message framing is validated, including known IN RDATA shapes and EDNS
  option lengths. Duplicate/misplaced/nonroot OPT records are malformed; nonzero
  EDNS versions are explicitly unsupported. Extended RCODE is retained.
- Up to 256 RRs are admitted in this initial private profile. Capacity exhaustion
  is distinct from malformed, unrelated and truncated messages, and must not
  become a negative DNS cache entry. No DNSSEC authentication claim is made from AD.

`make test-network-source-audit` verifies all reference hashes/include policy.
`test-network-dns-wire` runs native headers under ASan/UBSan with independent
bytes, compression/cycle/extent cases and inaccessible-page boundaries. The same
test entry runs under `test-userspace`; it is not evidence of live DNS transport,
cache policy, libc hostname resolution or interoperability yet.


The transaction backend is a native asynchronous contract: query bytes are copied
before accepted publication, accepted attempts receive one logical stop, and
completion consumes borrowed response views before backend RX retirement. Packet
and socket/DMA cleanup remains with the transport owner; a stop is not a physical
retirement proof. Scoped server snapshots, explicit monotonic deadlines, CSPRNG
IDs/jitter, bounded pressure retry and value-only stale callback rejection replace
foreign resolver globals and blocking waits. Host and native transaction tests
exercise those contracts; an independent host UDP/TCP fixture qualifies actual
nonblocking transport behavior without claiming native Tunix DNS integration.


Owning selection follows only connected answer-section aliases and exact canonical
owners. Native differences include order-independent traversal, explicit conflicting
alias/coexistence errors, bounded deduplication, closest-zone SOA negative lifetime,
referral rejection and absolute cross-packet alias expiry. `Io::classify` now permits
semantic failover before transaction completion. Native result-cache/continuation
code uses those owning values; no received packet views survive into cache entries.
The cache follows RFC 2308/RFC 2181 lifetime/key distinctions with explicit private
resource bounds, without importing a foreign cache implementation. FreeBSD NSS,
RPC/YP, nscache and libc namespace machinery remain excluded/reference-only.
