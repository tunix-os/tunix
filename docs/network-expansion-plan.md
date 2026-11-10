# Network expansion: runtime, DNS, DHCP and IPv6

Approved implementation direction. Runtime extraction, shared cross-owner turn
budgets, direct-request rotation, scoped work sysctls and optional boot tuning
are implemented; their contracts are in network-runtime.md and runtime-tuning.md.
DNS checked wire/name, TCP framing and owner-local retry/cancellation foundations
are implemented, along with owned answer selection, continuation, a private
result cache and bounded pending-request coalescing with independent waiters;
contracts live in network-dns.md. The native UDP/TCP engine adapter is implemented
and tested with controlled packets. Normal owner-loop wiring, configuration,
client/producer integration and DHCP/IPv6 remain pending.
Current contracts remain in network-runtime.md, network-configuration.md and the
protocol documents. Move completed-stage contracts there and trim this note as
work lands. N0–N8 in network-service-plan.md describe the earlier implementation.

## Execution and module boundaries

Common orchestration now lives in `userspace/services/network/runtime/service.hpp`,
with a separate work scheduler and pure tuning-file parser. Continue extracting
cohesive control and protocol boundaries during DNS; avoid a
simultaneous protocol rewrite or mechanical rename of the entire tree.

- `runtime/`: worker lifecycle, typed mailboxes, deadlines, work budgets and wakeups.
- `packet/` and `link/`: private packet ownership and NIC integration, extracted
  only where this improves a real boundary.
- Internet and transport modules: owner-confined IPv4/IPv6, UDP and TCP state.
- `resolver/`: DNS transactions, cache, upstream selection and request admission.
- `autoconf/`: interface-bound DHCPv4, DHCPv6 and SLAAC state machines.
- `control/`: configuration preparation/publication, inspection and tuning.
- Application integration: authoritative socket/resolver requests and direct lanes.

A module does not imply a dedicated thread. Multiplex independent state machines
on existing owners where appropriate; shard resolver work separately as needed.
All ordinary workers remain scheduler managed. Individual flows stay serialized
by logical owner. No blocking self-RPC through libc sockets, synchronous cross-owner
wait while holding state, or borrowed mutable pointers crossing queues.

Keep enrollment/authority/configuration separate from established data traffic.
Do not add a central dispatcher hop to every DNS transport or socket operation.
Retain exact provider incarnation, cancellation, bounded resource accounting and
explicit no-effect/unknown-outcome semantics.

The current producer/destination lane mesh grows quadratically. Measure allocated
queue bytes, empty scans and cross-owner handoffs at 1/2/4/8/16 owners before
expanding it. Use sparse lanes or another measured inbox design if needed; do not
assume that more threads or a full mesh scale indefinitely. Worker counts remain
startup settings initially: live owner migration/resizing needs separate lifecycle
work and must not be implied by a writable tuning value.

## Fair work scheduling and configurable controls

Use the existing provider-scoped sysctl API as the canonical live interface.
Retain the existing CLI/provider-selection syntax when extending tools. Do not
invent a second
mutation authority in `ip` or a new configuration daemon.

Expose the relevant budgets as validated parameters, rather than fixed loop
constants. Proposed families (final names/defaults follow measurement):

| Family | Parameters | Application boundary |
| --- | --- | --- |
| Owner work | RX frames, TX submissions, copied commands, direct requests, cross-owner messages per turn | Next owner turn |
| Fairness | Total items/time ceiling per turn, overdue-timer check interval, timer callback budget, rotating class/source selection | Next owner turn; mandatory timer progress cannot be disabled |
| Resolver work | Request/completion batch, admitted transactions, per-client outstanding limit, cache bytes/entries, retry/overall deadlines, upstream concurrency | Per turn, new admission or new transaction as documented |
| Pools/queues | Packet/resolver queue admission and retained-byte limits | New admission; reduction never revokes live storage |
| Observation | Profiling enable/sample rate and useful high-water resets | Explicitly documented sampling/reset boundary |

Per-source limits alone are insufficient: total work must stay bounded as owner
count grows. Rotate queue/class starting points and reserve progress for overdue
timers and control completions under continuous packet or DNS load. When a budget
expires with work pending, arrange another runnable turn; never park expecting a
new edge for already queued work. A time budget is a checkpoint target, not a hard
preemption guarantee for a single callback. Avoid per-packet clock reads solely
for budget enforcement; check at bounded batch boundaries using qualified clocks.

Specify units, defaults, min/max, scope, admission/live-update boundary and shrink
semantics for every control. Validate related settings coherently before publishing
a new generation. Allocation/authority/lifetime bounds are not bypassable knobs.
Preserve existing names such as `net.worker_batch` until callers have an explicit
migration; document its relationship to any new per-class settings.

Add persistent network tuning through an optional `/etc/network/network-srv.conf`,
loaded by the authorized boot configuration path. Use the same typed validation
and capability checks as live sysctl writes, with whole-file validation before
application. Static settings apply before DHCP/DNS activity. Provider restart
requires explicit reapplication; never let a stale configuration FD reconnect.
Do not claim this file or a sysctl file-loading mode exists until implemented.
`ip` remains interface/address/route administration; a thin convenience command
may reuse this control API later without becoming another source of truth.

Publish per-worker work counts, queue occupancy/high-water, oldest queued work,
deadline lateness, budget exhaustion, handoffs and memory pressure. Distinguish
wall latency from CPU time. Keep routine observations out of global owner pauses;
use sampled publications and explicitly mark their consistency. Scope configuration
coordination to affected owners where feasible; DNS cache operations and routine
lease timers must not invoke the whole-service administrative rendezvous.

## DNS stages

1. Finish runtime qualification and telemetry/scaling measurements. The initial
   extraction, work-budget fairness tests and persistent tuning integration are
   implemented; detailed queue-age telemetry and scoped rendezvous remain pending.
2. Add versioned resolver request/completion contracts and internal asynchronous
   UDP/TCP submission. Preserve process network context and scoped lookup rights.
   Do not reuse administrative admission for ordinary lookup: open_management
   currently denies capability-mode callers. Lookup must work through an already
   selected/delegated network context without granting configuration rights.
   Existing copied administrative RPC also has a five-second bound; return an
   admitted asynchronous lookup/result handle rather than blocking an owner or
   retaining a broker command through the entire DNS retry interval.
3. Wire the qualified native socket-engine adapter into normal owner loops,
   including admitted job submission, readiness interception and event routing.
   Wire codecs, retry, failover, questionless FORMERR/EDNS fallback and TCP framing
   are implemented. Host UDP/TCP peers and native engine state tests pass; live
   transport/Internet qualification remains pending.
   Register RetryPolicy parameters through scoped configuration/sysctls when
   introducing service admission. AAAA queries may use IPv4.
4. Integrate the qualified owning selector/continuation/cache with native resolver
   jobs. The bounded pending registry now implements scoped coalescing and independent
   waiter cancellation/deadlines, with host UDP and native state tests. Wire it to
   admitted clients and producer retirement; add per-link
   DNS/search/route-only policy. Static policy takes precedence over learned
   contributions; preserve exact view/configuration keys. Expose SelectionPolicy
   and CachePolicy parameters through scoped controls at service admission.
5. Extend getaddrinfo/getnameinfo and add resolve diagnostics; keep numeric and
   localhost paths available without networking. Read hosts in the caller's
   filesystem namespace. Native DNS policy is canonical; resolv.conf gets explicit
   compatibility import/export, not competing writers. Update httpget to resolve
   hostnames while preserving numeric overrides.
6. Qualify fairness, scaling, restart and actual hostname downloads. No initial
   DNSSEC validation, encrypted DNS, mDNS, LLMNR or public DNS server.

Adapt FreeBSD libc resolver algorithms and systemd-resolved's native/per-link
policy concepts, not their full execution environments. Existing source pin is
FreeBSD stable/15 `646a485c3b2f08906b3a75da656da3466438e758`; add exact source hashes,
licenses and adaptation ledgers before copying additional code.

## DHCP after DNS

Implement DHCPv4 bootstrap traffic without weakening ordinary socket admission,
then discovery/request/renew/rebind/expiry, conflict detection and release. Use
RFC 2131 and pinned dhcpcd code as references. Install lease-owned address, route,
MTU and DNS contributions atomically; preserve static/other-link policy.

Add dynamic address retirement: the existing EBUSY rule for bound addresses
cannot prevent lease expiry. Stop new use and withdraw expired state while
preserving live object/DMA lifetimes and reporting socket failures. Persist only
validated lease hints/client identity through ordinary filesystem-facing helpers;
packet owners never block on disk. Boot must remain responsive without a server.
Add inet dhcp configuration and inspect/renew/release operations. Switch QEMU demo
to DHCP only after qualification; retain static configuration.

## IPv6 after DHCPv4

Introduce family-aware internal flow/address types and versioned ABI extensions
without changing existing IPv4 layouts. Implement link-local/static addressing,
IPv6 framing/extensions/checksums, ICMPv6/PMTU/reassembly, Neighbor Discovery,
DAD and required multicast/MLD behavior. Audit NIC multicast reception first.
Then add SLAAC/router advertisements, address/router/DNS lifetimes, UDP/TCP,
source selection, scoped addresses and dual-stack application connection attempts.
Use FreeBSD netinet6 as the primary reference. Add DHCPv6 information/address
leases against RFC 9915; default routers still come from advertisements.
Forwarding, prefix delegation, NAT66 and IPsec remain outside initial scope.

## Qualification gates

Each stage needs focused host tests, sanitizer/race coverage where appropriate,
live userspace and sequential Linux/FreeBSD peer qualification. Exercise cancellation,
provider loss, stale identities, queue pressure and failed preparation. DNS/DHCP
need explicit-clock loss/spoof/expiry tests. Fairness tests must keep traffic busy
while verifying bounded timer/control progress, not merely idle timer behavior.

Compare single-flow and many-flow/request loads separately at multiple owner
counts; record latency, goodput, memory and CPU cost. Run performance VMs sequentially
with verified host placement and no concurrent builds; guest services remain
scheduler managed. Run required hardware-wait/AUTO/masked service profiles after
runtime changes, plus the NIC/IOMMU matrix after transport integration. Finish
with N100 hostname downloads and lease recovery; use a controlled IPv6 router
fixture when the physical LAN lacks IPv6. Preserve concise evidence and remove
obsolete bulk artifacts.

## References

- FreeBSD pinned source: https://github.com/freebsd/freebsd-src/tree/646a485c3b2f08906b3a75da656da3466438e758
- systemd resolver: https://github.com/systemd/systemd/blob/main/man/systemd-resolved.service.xml
- dhcpcd: https://github.com/NetworkConfiguration/dhcpcd
- DNS TCP: https://www.rfc-editor.org/rfc/rfc7766
- DHCPv4: https://www.rfc-editor.org/rfc/rfc2131
- IPv6 ND: https://www.rfc-editor.org/rfc/rfc4861
- DHCPv6: https://www.rfc-editor.org/info/rfc9915/
