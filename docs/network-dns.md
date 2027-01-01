# DNS resolver

`network-srv` resolves names on its existing socket owners. Libc, `resolve`
and applications using the system resolver share one policy per network
provider. Static routes take precedence over learned DNS settings.

## Encrypted DNS and local validation

Transport and answer validation are independent. [DNS over HTTPS](https://www.rfc-editor.org/rfc/rfc8484)
protects the connection to a recursive resolver. [DNSSEC](https://www.rfc-editor.org/rfc/rfc4035)
lets Tunix verify signed answers, including authenticated denials of existence.
An HTTPS provider can still observe questions, withhold answers and choose
what to return for unsigned names.

| `ip dns dnssec` mode | Signed and valid | Proven unsigned delegation | Bogus, indeterminate or expired |
| --- | --- | --- | --- |
| `off` (default) | No local validation | No local validation | No local validation |
| `validate` | Accept | Accept | Reject |
| `require` | Accept | Reject | Reject |

`require` excludes legitimate unsigned domains. Use `validate` for general
browsing with a DNSSEC-capable upstream. Both validating modes require EDNS
and an accurate wall clock. Set the clock before relying on a hostname for
time synchronization.

This example selects a public HTTPS provider for this boot. It requires
network administration rights.

```sh
ip dns doh 1.1.1.1 https://cloudflare-dns.com/dns-query
ip dns dnssec validate
ip dns show
resolve example.org.
```

`doh` replaces the static servers and domain rules. For an atomic change
use `ip dns load` with [a resolver file](#resolver-configuration-file).
`ip dns dnssec off` stops local validation. `ip dns clear` removes static
servers and routes, allowing learned servers again. These commands preserve
the other options. No external provider is selected by default.

### Trust and lifetime

| Owner | Contract |
| --- | --- |
| Application | Uses native resolver descriptors. Ordinary HTTP, HTTP/2 and other application data stay on the regular socket path. Applications with a private resolver can choose a different DNS policy. |
| `network-srv` | Owns routing, deadlines, coalescing, result selection and validation. The peer's AD bit never supplies a verdict. |
| [Signed `doh-srv`](service-identity.md#network-bootstrap-authority) | Multiplexes DNS POSTs over verified HTTP/2. Uses the numeric endpoint for connection setup and the URL host for SNI and certificate checks. No recursive bootstrapping, proxies, cookies, redirects or plaintext retries. |
| Validator | The private libunbound event adapter submits every DS, DNSKEY and other subquery to the same owner and upstream. It has no independent network path. Classic UDP retries truncation over TCP. |
| Trust material | TLS uses a snapshot of the root-owned CA bundle at helper start. DNSSEC uses the [IANA root DS records](https://www.iana.org/dnssec/files) in `resolver/anchors.hpp`. Update anchors with the signed service after verifying IANA's signed publication. There is no automatic anchor management. |

Each owner retains its private connection to the authenticated child.
Only a new incarnation published by the original supervisor can replace it.
Connection loss fails affected exchanges. New work can reconnect after
restart. The helper returns DNS wire data and HTTP Age. The owner checks
the question and adjusts TTLs before caching. Validating jobs bypass the
ordinary result cache so that the validator enforces signature lifetimes.
Policy generation, route, upstream and clock changes separate validation
contexts.

Basic recovery builds omit the TLS and validation libraries. They reject
protected configurations. A disk boot without a usable CA bundle can still
use classic DNS and DNSSEC, but HTTPS lookups fail.

### Verification

Use `make -j32 test-dns-protected` or `test-dns-protected-uefi` with a
host Python containing `dnspython[dnssec]` and `h2`. The dedicated build
uses a local DNS root and a temporary TLS certificate. It exercises signed
delegations, unsigned zones, expired signatures, tampered data, scope
separation and helper replacement. Never deploy the fixture image.
`test-dns-protected-live` separately uses the production trust stores,
a public resolver and host `tcpdump` to check for plaintext DNS.

## Names and packet views

`Name` stores canonical uncompressed DNS wire bytes, including label lengths and
the final root byte. ASCII case is folded; opaque label bytes remain distinct.
A dot or NUL inside a wire label cannot masquerade as a text separator/terminator.
`parse` accepts ASCII host-style labels (including A-labels), root and one trailing
dot; it does not perform Unicode conversion or escaped-name input parsing.

`decode` accepts compressed names with checked packet bounds and a 255-byte expanded
wire limit. Like glibc, it bounds compression traversal by the message length.
Unsupported extended labels,
cycles, out-of-range targets and truncated tails fail without modifying output.
These are private implementation contracts, not a public resolver ABI.

`query` encodes one recursive IN A/AAAA/CNAME/PTR question. It optionally advertises
version-zero EDNS with a default 1232-byte UDP payload limit; zero disables EDNS.
The caller supplies transaction ID/entropy and retains the exact question for
matching. Buffer/type checks precede mutation.

`Response::parse` verifies header, ID and exact canonical IN question, then checks
whole-message RR framing. A matching UDP TC response requests a separate TCP
attempt rather than publishing partial answers. Truncated, unrelated, malformed
and unsupported-version outcomes are distinct. Record counts follow the header
and must fit the checked packet extent, including the 65,535-byte TCP wire limit.

Selection reuses inline scratch for small replies and grows its workspace on
demand. Allocation failure reports capacity before any selection is published.
The parser rejects trailing bytes outside records.
The transaction layer treats a matched questionless FORMERR as an error hint,
never as an answer. Other questionless responses do not publish results.

A `Records` iterator yields checked owner/type/class/TTL/RDATA views by answer,
authority and additional section. It borrows the complete packet because RDATA
compression pointers may refer outside their RR. Consume it before releasing the
packet, or retain an immutable packet reference across an asynchronous boundary.
Do not share mutable packet backing with another owner.

Known IN A/AAAA lengths, CNAME/PTR name extents, SOA layout and EDNS option extents
are checked. `soa_ttl` computes the negative-TTL bound, including the received-TTL
high-bit rule. Answer selection below determines the applicable alias chain/SOA.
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

`Transaction` owns one immutable question, the admitted IPv4/IPv6 server
identities, retry policy and absolute deadline. It is confined to one logical owner; it does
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
randomized jitter. `Io::classify` performs semantic selection before completion:
invalid graphs/referrals can fail over, and capacity failures stay distinct.
A valid UDP TC response retries TCP on the same server; TC on
TCP fails over rather than looping. Matched FORMERR/BADVERS or unsupported EDNS
version retries without EDNS once per upstream.

A strict questionless FORMERR may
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
The caller must stop/cancel before destroying an active object. Coalescing cancels the wire transaction only when its final interested waiter leaves;
one client's cancellation must not cancel other clients' shared lookup.

## Owning answers and continuation

`select_answer` consumes a validated response bound to its exact question. It
uses one reusable owner-private `AnswerWorkspace`, decoding each RR owner once.
`Selection` owns every name/address and survives packet destruction. Only
answer-section IN records at the original name or an explicitly connected CNAME
target can supply results. Additional addresses, unrelated aliases and foreign
classes cannot populate a result. Record order does not determine alias traversal.
Conflicting CNAME targets, cycles, CNAME/data coexistence and NXDOMAIN/data
contradictions fail without publishing partial results. When DNSSEC is enabled
the validator runs before selection. Unsynthesized DNAME remains unsupported.

The selector allocates address and name storage as records arrive. Small sets
stay inline and larger sets share immutable backing across cache and pending
results. `SelectionPolicy` can request smaller address or target budgets.
Duplicates contribute to the minimum TTL and occupy one result slot. Alias
history grows on demand under the same 16-redirect policy as systemd-resolved,
including across follow-up queries. Explicit CNAME queries return their direct
target. Exceeding a selected bound reports capacity.
[systemd-resolved answer allocation](https://github.com/systemd/systemd/blob/v257/src/resolve/resolved-dns-answer.c)
[systemd-resolved redirect policy](https://github.com/systemd/systemd/blob/v257/src/resolve/resolved-dns-query.c)

Legacy fixed-size result reads hold up to 32 addresses per family or eight
name targets. `TUNIX_RESOLVE_PAGED` exposes complete sets with separate page layouts.

NOERROR/no-data and NXDOMAIN are distinct. Negative cache lifetime requires an
authority SOA enclosing the final canonical name; the closest applicable zone
wins, bounded by SOA TTL, MINIMUM and the CNAME chain. A more-specific delegation
prevents using a parent SOA as negative proof. Unrelated SOAs contribute nothing.
Negatives without SOA remain usable uncached replies. A CNAME-only response
without negative proof requests a further query; a referral is not NODATA.

`Continuation` carries visited names and absolute CNAME expiry across those
queries. It rejects cross-packet loops, mismatched questions and total-depth
exhaustion without changing its path/output. Final results retain the original
question as their cache key. Slow followups cannot restart a prior alias TTL;
zero-TTL aliases remain usable for the current lookup but prevent combined caching.
The coordinator must retain the original resolver view and lookup deadline too.

## Private result cache

`Cache` is owner-confined. It allocates result records and hash buckets as
answers arrive. Keys include provider incarnation, resolver view, configuration
generation, canonical query and type. Classes are IN only. Hashing distributes
names but does not authenticate them.

Positive results and SOA-backed negatives expire without extending received TTLs.
NXDOMAIN without an alias path can satisfy another query type for the same name;
NODATA remains type-specific. Aliased NXDOMAIN stays type-specific so it cannot
hide the CNAME itself. There is no descendant NXDOMAIN inference. TTLs returned
from hits are rounded down from remaining absolute lifetime. A result copy remains
valid through eviction, policy changes and cache clearing.

`CachePolicy` controls entries, charged bytes, positive/negative TTL and the
number of evictions allowed on one insertion. The default entry allowance is
4,096, matching [systemd-resolved's unicast cache](https://github.com/systemd/systemd/blob/v258/src/resolve/resolved-dns-cache.c#L18-L20).
Tunix also defaults to a 4 MiB logical byte allowance, TTL caps of 86400/900
seconds and 16 evictions per insertion.

Either a zero entry or byte allowance
disables caching. TTL caps affect new insertions. Zero TTL is never raised to a
minimum. Shrinking the allowances evicts cached values at the owner boundary.
`charged_bytes` includes live entries and their address backing. `index_bytes`
reports hash backing separately. Both exclude allocator rounding, workspaces
and other service memory.

Under pressure, the cache reclaims the least recently used entries. It drops
observed expired entries as it walks their hash bucket. If reclamation or
allocation cannot make room, the current DNS result still goes to clients.
Read-only statistics count hits/misses, expiry, eviction,
invalidation, uncacheable replies and insertion pressure. No stale-serving policy,
packet pointer, global cache lock or learned cache entry grants authority.

## Native socket transport

`SocketTransport` translates transaction attempts into direct calls on the existing
owner-local UDP/TCP server classes. It does not create kernel FDs, call libc socket
functions or synchronously RPC to `network-srv` itself. The enclosing backend must
revalidate the selected server's exact link/generation against current routing and
supply the bound local address. These numeric labels do not grant lookup authority;
that comes from the separately admitted client/network context.

Admission copies the query, reserves an internal endpoint and binds a CSPRNG-chosen
port in 49152–65535, with up to eight collision attempts. Each attempt uses a fresh
connected endpoint. Internal jobs and kernel-backed descriptions have separate
cookie realms inside the socket engines; only a trusted in-process argument selects
the internal realm. No wire flag or public ABI selects it. Endpoint IDs still share
the service's nonrecycled allocator, and cross-realm operations fail with EBADF.
Internal readiness is intercepted by endpoint before kernel broker publication.

Create/read offers use the existing reserve/copy/acknowledge protocol. Completion
is deferred: start and socket callbacks never invoke a transaction recursively.
Poll returns a value-identified event with borrowed packet storage, consumed before
the next poll/stop. Round-robin slot and receive budgets bound each turn. Socket
backpressure parks behind readiness/credit notifications with a one-millisecond
retry fallback, rather than continuously rescanning an unavailable sender.

The adapter allocates a record for each admitted upstream attempt. Each has a
512-byte query limit and a 4096-byte receive chunk. TCP framing allocates
message storage from the validated length prefix, up to the 65,535-byte wire
limit. Slot retirement releases that backing.

TCP handles partial writes, split length prefixes/bodies, multiple coalesced frames,
connection failure and EOF. Buffered suffixes request another owner turn without
waiting for a new readiness edge. Oversized/truncated UDP input fails explicitly;
it cannot become a successful partial DNS answer. Ordinary EDNS policy advertises
at most 4096 bytes.

DNS queries use a trusted owner-local atomic-DF hint:
queries are bounded to 512 bytes, avoid fragment-ID leases and do not wait for
the provider-restart quiet period used by fragmentable UDP. Oversized paths
report EMSGSIZE through the owner error lane. Public socket requests cannot
select this internal hint; ordinary fragmentable UDP keeps its existing gates.

Stop releases local endpoint registration; the native TCP engine
retains orphan connections and retransmit bytes until protocol retirement. Slot
reuse cannot reclaim those buffers or any NIC/DMA backing.

The backend must stop all admitted attempts before destroying the adapter and
socket engines. `resolver::Service` supplies admission and the normal worker loop
drives the adapter without a separate resolver thread or self-RPC.

## Owner coordinator

`resolver::Owner` composes the native transport, transactions, answer workspace,
alias continuation, result cache and pending registry on an existing logical
socket owner. It adds no thread, CPU affinity, global lock or self-RPC. Jobs
and waiters allocate on admission and retire with their requests. Cache records
allocate on insertion. Trusted `Lookup` snapshots carry the exact
resolver view/epoch, upstreams, retry and result-selection policy. Equal keys with
conflicting live snapshots are rejected. Neither view numbers nor upstream
addresses replace network-context admission. Group IDs are shard-local; routing
must retain the owning shard and provider incarnation.

Every accepted waiter first enters the pending ledger, including cache hits.
Cache replies therefore preserve duplicate detection, completion credits, quotas
and peer-loss behavior. A cached RRset that exceeds a new selection bound cannot
bypass that bound; it is queried again under the new policy. Cache admission
pressure never fails an otherwise valid result. Proven negative answers use the
same typed/wildcard cache rules as positive results.

Alias followups preserve one absolute producer deadline and accumulated TTL/loop
history. Each followup gets a fresh nonrecycled wire identity, so an old attempt
cannot match a restarted transaction with a reset attempt counter. Selection and
continuation finish before borrowed packet backing retires. Followup transaction
replacement and producer-retirement acknowledgement happen only after the calling
transaction method returns. A completed transaction is never reconstructed from
inside its own callback.

Clients retain independent deadlines and cancellation. Producers with no interested
unexpired waiter stop before another submission, even if bounded waiter scanning
has not yet emitted their timeout callbacks. Completed answers remain owning
snapshots; TTLs age from their completion timestamp while queued for delivery,
without compounding age across different waiters. Shutdown rejects new admission,
queues producer cancellation and drains existing completion/discard credits.
Destroy the coordinator and socket engines only after `drained()`.

The private default profile admits eight groups with 32 waiters each.
Per turn it visits up to four jobs,
scans at most four attempts per transport poll and returns up to four wire events.
It uses the pending registry's bounded scanning/
completion/stop budgets. Persistent cursors rotate work; queued frames and ready
results keep the owner runnable. `WorkPolicy` is live per-turn configuration;
zero job/event budgets are invalid. Pending limits affect new admissions, and
cache limits follow the existing shrink rules. Retry/selection policies stay
frozen per job. The native policy snapshot/replacement below publishes these
parameters without the whole-service route-configuration rendezvous.

## Pending lookups and cancellation

`Pending<Groups, PerGroup>` is an owner-local registry. It allocates group and
waiter records on demand. The template sizes supply default policy. Exact keys combine
canonical name/type, provider incarnation, resolver view/configuration generation
and an execution-policy epoch. Matching requests share a producer while retaining
independent client/request identities and deadlines. Client identity comes from
trusted admission, not a caller-supplied UID. The outer peer layer prevents replay
of completed requests and reuse of detached client identities.

A timeout or cancellation affects one waiter. Only loss of the last interested
waiter queues producer cancellation. Peer loss discards results and completion
credits without sending to a replacement peer. A terminal result owns its data;
its event timestamp determines whether each waiter met its deadline, even when
bounded delivery runs later.

Stop/reply/discard callbacks are nonblocking and
nonreentrant; replies consume the borrowed answer pointer before returning.
Process queued stops after polling returns, then acknowledge logical producer
retirement after its completion/cancellation method returns. Groups remain charged
until both their waiters and producer registration have retired. This acknowledgement
is not a DMA fence or permission to release independently retained transport backing.

Group, per-group and per-client quotas bound admission. Full matching groups reject
additional waiters rather than bypassing their bound with duplicate queries. Limit
reductions affect new admissions; accepted work drains. Nonzero scan/completion/stop
budgets and a persistent cursor bound each owner turn. Nonrecycled group identities
make delayed callbacks inert. Empty retained groups wait for retirement events
rather than spinning. Policy and owner-local statistics remain private until the
native service adapter publishes scoped controls.

## Source and qualification

The layer adapts selected FreeBSD stable/15 libc nameser/resolver routines at the
same exact revision as the existing TCP/IP references. Original notices remain
in native files; `third_party/freebsd-net/DNS-PORT.md` records boundaries and
changes. Source auditing covers the pinned nameser/resolver/getaddrinfo references.

`make test-network-dns-wire` runs ASan/UBSan against the production headers with
independently encoded messages, name/record limits, compressed CNAME/SOA records,
EDNS/RCODE/error cases, TCP split/coalescing/lifetime cases, deterministic hostile
mutations and real guard pages.
The same source is compiled freestanding and executed by `make test-userspace`.

`make test-network-dns-transactions` tests the production state machine with
explicit clocks, admission failure, frozen policy, ID collisions, stale/wrong
callbacks, server order, EDNS error variants, TCP failure, pressure, cancellation
and deadline saturation. The same test source runs in native userspace.
`make test-network-dns-answers` covers order-independent aliases, owner/section
filtering, PTR/AAAA, negative proofs, cross-packet TTL/loop handling, owned-result
lifetime, cache isolation, expiry, wildcard/type-specific negatives and pressure.

`make test-network-dns-pending` covers coalescing, independent deadlines,
cancellation, peer loss, policy isolation, quotas, bounded delivery and producer
retirement; the same source runs in native userspace.

`make test-network-dns-sockets` runs the actual Tunix UDP/TCP server classes
through an explicit-clock packet boundary under ASan/UBSan, and the same source
runs in native userspace. It covers source/peer selection, internal/application
cookie coexistence, offer commits, backpressure, stale endpoints, TCP split and
coalesced frames, truncated UDP/EOF and a transaction's UDP-to-TCP fallback.
This qualifies the internal adapter without host sockets; it is not live NIC or
external DNS qualification.
The socket-engine change also passes the eight Intel/AMD BIOS/UEFI single-/multi-unit
NIC profiles and Linux/FreeBSD TCP peers. Those regressions exercise ordinary
application sockets, not DNS interoperability.

`make test-network-dns-owner` composes the production coordinator with the real
native socket engines. Host sanitizer and native userspace cases cover shared
queries, deferred cache replies and TTL aging, provider isolation, absolute alias
deadlines/loops, UDP-to-TCP fallback, SOA-backed negative caching, disabled-cache
success, result limits, cancellation, peer loss, shutdown and one-item budgets.

`make test-network-dns-peer` uses a host-only nonblocking socket adapter against
independent loopback UDP/TCP peers. It checks ordinary answers, EDNS downgrade,
truncation/TCP framing, old IDs, malformed packets, partial TCP EOF, failover,
NXDOMAIN, semantic referral/conflict failover and retry exhaustion with exact
accepted-attempt retirement. Shared-lookup cases verify one wire query with four
independent waiters and last-waiter cancellation with producer acknowledgement.
Its completions use the production answer selector. This is
real host I/O, not Tunix driver/transport or Internet DNS qualification. No external
DNS server or LAN configuration is used.

`test-network-dns-service` runs the descriptor adapter against real native socket
engines under ASan/UBSan; the same source runs in `test-userspace`. It covers
CREATE publication, result offer cancellation/retry, EOF, policy generations,
coalescing and cancellation of one waiter. The NIC multi-device fixture adds a
real UDP/TCP loopback responder and requires `network-dns-live: PASS` on both provider
incarnations. It checks scoped policy rights, mandatory CLOEXEC, poll, failed
copyout, forced UDP-to-TCP fallback, capability-mode lookup and retained handle
failure after provider retirement. These controlled tests do not qualify external
DNS servers, hostname downloads or physical NIC DNS interoperability.

## Native request descriptors

`<tunix/resolver.h>` defines `tunix_resolve_start(query)`. The process's selected
network context chooses an exact provider incarnation; lookup works in capability
mode and grants no administration/NIC authority. No context or a retired context
fails admission. A handle never reconnects to a replacement provider.

New CREATEs hash the canonical name onto a logical owner; equivalent names share
cache/pending work across applications. Type is omitted for NXDOMAIN reuse. Later
commands route by the resulting endpoint identity. This does not pin any thread
to a CPU or bypass view/generation keys.

V1 accepts one IN A, AAAA, CNAME or PTR question or a native TU_RESOLVE_ADDRESSES
operation, an uncompressed wire-label name,
an optional absolute monotonic deadline, NONBLOCK and explicit SEARCH. Without
SEARCH the native question remains absolute. The label representation
preserves opaque dots/NULs and rejects compression. AAAA lookup over an IPv4 DNS
transport does not imply IPv6 connectivity. The returned read-only FD is always
CLOEXEC and uses ordinary FD transfer, rights and endpoint quotas. The owner
allocates each session on admission and indexes it by provider endpoint.
Upstream jobs, cache entries and waiters have separate limits.

CREATE reserves a handle; only the kernel's publication ACK starts the lookup.
Lack of configured upstreams completes with UNAVAILABLE, not a hardcoded public
resolver. Resource exhaustion after publication is an asynchronous RESOURCE
result. `poll` reports completion. `read` requires space for the complete fixed
result and returns exactly one owning result, followed by EOF in the legacy
formats. The result carries
status, answer kind, minimum remaining TTL, canonical name and bounded address or
target RRset. Unused output bytes are zero. A failed copyout cancels the read offer
and preserves the result; TTL ages while it remains unread. EOF stays readable.

Single-question requests retain the 2872-byte V1 result. TU_RESOLVE_ADDRESSES
uses a 1576-byte result identifying both the selected absolute candidate and
its canonical name. It carries up to 64 addresses, with a bit per IPv6 entry.
The native operation submits ordinary A and AAAA wire queries.

Set `TUNIX_RESOLVE_PAGED` on an A, AAAA or coupled query and read successive
`tunix_resolve_address_page` records. The page identifies the complete result
size, the IPv6 prefix length, and the page's offset and count. IPv6 addresses
precede IPv4. The canonical and queried names identify the same snapshot across
all pages. An unsuccessful lookup returns one empty page with its status.
Successful copyout commits that page; a failed copy leaves it available for
retry. The last page is followed by EOF. Libc `getaddrinfo()` uses this format.

PTR and CNAME queries with the same flag read `tunix_resolve_target_page`
records, with the same copy and EOF rules. Each page carries up to eight
distinct names in wire order. `getnameinfo()` follows glibc's single-name
behavior using the first PTR result. [glibc PTR result selection](https://github.com/bminor/glibc/blob/glibc-2.41/resolv/nss_dns/dns-host.c)

Final close detaches that waiter; coalesced peers continue. Detached endpoint IDs
never recycle, so late completions cannot reach a new handle. Jobs remain charged
until producer registration retires, and TCP orphans/DMA have independent lifetime
rules. Shutdown drains resolver producers before destroying native socket engines.
The descriptor is distinct from a socket. Socket operations and direct
socket enrollment reject it. See [Internet address APIs](network-addresses.md)
for the `getaddrinfo`, `getnameinfo` and legacy host lookup contracts.

## Scoped DNS policy

Use `TU_NET_RESOLVER_DUMP` on an existing network management FD. Read the policy
header and its generation first, then page upstreams, suffixes and server
membership indices at that generation. A `TU_NET_VECTOR_DNS` edit supplies the
complete policy in a sealed shared object. It requires CONFIGURE plus FD write
rights. The provider validates all offsets, values and attachment identities
before publication, and returns EAGAIN for a stale edit or observation.
Provider incarnation comes from the management FD. Normal lookup never opens it.
`TU_NET_RESOLVER` and `TU_NET_RESOLVER6` retain their v1/v2 layouts. Legacy
observations return E2BIG when the current policy exceeds their array sizes.

The initial policy has no upstreams. Centrally configured policy allocates up to
256 upstreams and 256 suffixes, matching systemd-resolved's manager counts.
Learned link contributions use a separate publication.

An optional interface/attachment pair restricts classic DNS admission to that current route. Zero pairs use ordinary routing. Upstream identity
is not an additional capability. Scoped servers bind an eligible source on their exact interface/attachment,
including when a globally preferred route uses another link. Stale/down or
unroutable scopes fail instead of borrowing another link.

Network configuration cannot move a bound source to another attachment while its socket remains live.
[systemd-resolved manager admission counts](https://github.com/systemd/systemd/blob/v257/src/resolve/resolved-manager.h)
Each admitted transaction sizes its retry and EDNS downgrade state from its
selected upstream list. The legacy management request's array size does not
limit that internal state.

### DHCP-learned DNS settings

DHCPv4 contributes server addresses across active leases, ordered by server
preference and interleaved across interfaces. Each entry is tied to the
lease address and its exact attachment. Static general servers and an explicit
root rule take precedence over learned servers. Private static domain rules
keep their original server indices, and their failures remain final.

New requests use the new resolver view after lease publication or expiry.
Learned lists use immutable vectors. A learned suffix may match contributions
on multiple interfaces with the same longest canonical suffix. Each selected
endpoint retains the attachment generation of its own contribution.

Learned publication under allocation pressure is retried by the IPv6 control owner.
New work needing that learned view returns unavailable until publication succeeds.
Management snapshots and edits contain static policy. Use `ip dhcp show` to
inspect each lease's DNS list.

The resolver starts with these defaults:

| Setting | Default |
| --- | --- |
| Transaction timeout | 5 s |
| Retry policy | 500 ms initial retry, 2 s retry cap, 10 ms backpressure retry, 3 rounds |
| EDNS payload | 1,232 bytes |
| Answer limits | 16 aliases; addresses and name targets may fill the DNS wire extent |
| Concurrent work | 8 groups, 32 waiters per group |
| Work per turn | 4 jobs and 4 events |
| Scan, reply and stop budgets | 64, 16 and 4 respectively |
| Cache | 4,096 entries, 4 MiB logical budget, 16 reclaim steps |
| TTL caps | 86,400 s positive, 900 s negative |

Take a management snapshot before editing. The management header specifies
the units for each field.

The address policy is per IP family, with zero
selecting the DNS wire extent. Group and waiter admission limits are tunable
independently of per-turn work. Maximum quanta are 8 jobs/turn and 4 wire
events/turn. Scan/reply/stop maxima are 256/256/8 and must be nonzero.

Cache entry and byte allowances are separately tunable. Reclaim steps are 1–8192.
TTL caps are at most INT32_MAX.

Zero groups/waiters reject new admissions;
zero cache entries/bytes disables cache insertion. Reductions do not revoke live
jobs. Each descriptor supplies one pending-client identity and at most two
simultaneous questions.

Active handles use the common broker memory budget and
descriptor limits. Allocation failure before publication returns `ENOBUFS`.
An owner processes queued continuations and readiness publications under its
completion budget, independently of how many completed descriptors remain open.

Cold policy publication uses a short mutex only to copy values and a nonrecycled
revision. Active owners refresh at turn boundaries; idle owners refresh on new
admission. Inactive DNS adds no clock reads or waiter/session scans to ordinary
packet turns. Retry/selection and upstreams remain frozen for active jobs; each revision uses a distinct cache and
coalescing key. Per-turn budgets apply on refresh, and queued completions continue
progressing even when admission is disabled. No packet-path global rendezvous,
dedicated worker pin or filesystem read is introduced.

Protocol references: [negative caching](https://www.rfc-editor.org/rfc/rfc2308)
and [RRset/TTL clarification](https://www.rfc-editor.org/rfc/rfc2181).

## Configuration files and tools

`ip dns show` inspects this exact provider. `set IP_ENDPOINT...` replaces its
upstream list and clears domain rules; `clear` removes upstreams and rules.
`option NAME VALUE` changes one `tunix_dns_options` parameter. Names match header
fields, including `_ns` units; the provider validates related limits atomically.
`set` creates unscoped entries; use `bind` or `load` to configure their links.

### Resolver configuration file

`ip dns load [FILE]` defaults to `/etc/network/resolver.conf`. Whitespace
separates fields; `#` introduces a comment.

| Directive | Effect |
| --- | --- |
| `nameserver IP_ENDPOINT [dev INTERFACE]` | Declare an upstream. Resolve an optional interface through the retained management FD. |
| `doh IP_ENDPOINT HTTPS_URL` | Declare an HTTP/2 POST endpoint. The default port is 443. Supply a hostname and path in the URL. Put any custom port on the numeric endpoint. |
| `dnssec off`, `dnssec validate` or `dnssec require` | Set validation for all selected servers, including learned ones. |
| `route DOMAIN [SERVER_INDEX...]` | Associate the routing suffix with upstreams. |
| `search DOMAIN [SERVER_INDEX...]` | Declare a search suffix and its optional upstreams. |
| `option NAME VALUE` | Override the corresponding snapshot option. |

Number both kinds of upstream from zero in declaration order. Each route
and the remaining default set must use a single transport. The following
policy keeps a local suffix on classic DNS and uses HTTPS elsewhere.

```text
nameserver 192.0.2.53
doh 192.0.2.54 https://resolver.example/dns-query
route internal.example 0
dnssec validate
```

Replace the example endpoints and choose a validation policy appropriate
for the private zone. HTTPS endpoints currently require ordinary routing.
A link-bound HTTPS endpoint is rejected.

The parser allocates
space for complete lines and preflights the entire file before replacing one
exact-generation snapshot. Unknown directives, malformed values or provider
rejection leave the prior policy intact. Success replaces all servers and
domain rules; unspecified options keep their snapshot values. Init loads the
optional file after provider selection and before interface setup. Reapply
after service restart; there is no file watcher.

IPv4 endpoints use `IPv4[:PORT]`; IPv6 uses `IPv6` or `[IPv6]:PORT`.
Link-local upstreams require `dev INTERFACE` in a file, or a `%INTERFACE`/
`%interface-id` endpoint zone (inside brackets when a port is present). Both families share one policy
and scope-selection transaction through the variable-length management API.

`ip dns import-resolv [FILE]` explicitly imports nameserver-only IPv4/IPv6 policy from
`/etc/resolv.conf`; unsupported search/domain/options directives fail.
`ip dns export-resolv` prints nameserver lines to stdout and refuses HTTPS servers,
DNSSEC policy, scoped or nonstandard-port entries and domain rules.

Fresh demo NAT roots learn `10.0.2.3` from DHCPv4. Static NAT roots configure
that forwarder in the resolver file. Isolated roots contain a commented policy. Existing disk roots are not
silently rewritten. `resolve [-4|-6] NAME` prints addresses; `resolve -r ADDRESS`
uses PTR lookup. `httpget` resolves IPv4/IPv6 hostnames and tries returned addresses;
`--address` remains a numeric override and preserves the URL Host header.

The internal DF query path lets DNS use IPv4 during the initial recovery
period for fragmentable traffic.

## Scoped routing and search execution

The selected, equally longest label-aware suffix determines the complete upstream
set. A failed/unavailable matched scope never falls through to less-specific or
general servers. An empty membership list deliberately makes a suffix unavailable.
Server ordinals reference the policy's ordered upstreams. Duplicate canonical
suffix rules are rejected, so put equal-scope servers in one member list.
SEARCH includes routing as well as suffix expansion. Zero flags makes a rule
route-only.

Unreferenced servers form the general pool when no rule matches. A `.` rule is
an explicit default and is recommended when defaults should remain independent
of changes to other domain rules. For example:

```text
nameserver 192.0.2.53 dev wan0
nameserver 10.0.0.53 dev lan0
route . 0
search corp.example 1
route restricted.example
option ndots 1
```

Here private queries use server 1 only; `restricted.example` is unavailable,
and other absolute names use server 0. `ip dns route|search DOMAIN [INDEX...]`
adds a rule; `ip dns routes-clear` removes them.
`ip dns bind INDEX dev INTERFACE` scopes an existing upstream through the same
retained management FD. `ip dns show` prints the ordered
rules. Compatibility import clears native domain rules; export refuses to lose
this policy silently. Learned servers enter the general view only when the
static policy leaves that view open.

`resolver/domains.hpp` selects scopes without granting authority and prepares
owning search candidates. Terminal-dot libc inputs suppress SEARCH, including
correct handling of escaped literal dots. ndots defaults to 1 and is configurable
from 0 through 15. ndots chooses exact-first versus suffix-first order. Candidates
are deduplicated; overlong expansions are omitted without truncation. Route-only
suffixes never enter the search list.

A request freezes its candidates, shared routing snapshot, policy/view identity
and one overall deadline at publication ACK. Upstreams for each attempted
candidate are selected from that snapshot. Each expanded absolute name has a separate
cache/coalescing key; an expanded negative answer is never cached under the
unqualified input.

### When a search continues

| Candidate outcome | Resolver action |
| --- | --- |
| Valid negative answer | Try the next explicitly configured candidate within the original deadline. After a scoped candidate, suppress an unmatched unqualified tail so the name cannot leak to the general pool. |
| Empty or unavailable matching scope | End the request in that scope. |
| Upstream failure, resource error or timeout | End the request with that error. |
| Coupled A/AAAA lookup | Both families use the same candidate, upstream set and deadline. One positive can succeed alone. Advance to another suffix only after two valid negatives. |
| Family-specific aliases | Each answer must have a valid chain for the selected name. When two positive answers have different targets, return both sets of addresses and use the fully qualified candidate as their common name. |

Coalescing is owner-local. Absolute and search requests with different original names can land on different owners.

Continuation admission is staged until the owner callback returns; no recursive
pending-registry mutation occurs. Search steps never reset the caller deadline.
Policy edits affect new requests while live requests keep their frozen snapshot.
Work budgets and admission quotas apply live; a continuation can report RESOURCE.
Interface/route publication advances the owner's cache-view identity and clears
its cache; late old-view answers cannot seed new lookups.

`test-network-dns-domains` checks pure matching/candidate boundaries under
ASan/UBSan and natively. `test-network-dns-service` additionally checks strict
failure, empty routes, frozen search policy, overall timeout, no general tail,
validation limits and cache-view changes. The live NIC test requires the scope
marker on both provider incarnations and checks an unavailable private resolver
against a working general responder, libc search and absolute input behavior.
Host and live tests also check that an AAAA success paired with A NODATA keeps
both families on the selected candidate. The host fixture covers common and
family-specific CNAME targets. Conflicting aliases within a single answer
remain invalid.
