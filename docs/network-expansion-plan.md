# Network expansion: runtime, DNS, DHCP and IPv6

Approved implementation direction. Runtime extraction, shared cross-owner turn
budgets, direct-request rotation, scoped work sysctls and optional boot tuning
are implemented; their contracts are in network-runtime.md and runtime-tuning.md.
DNS checked wire/name, TCP framing and owner-local retry/cancellation foundations
are implemented, along with owned answer selection, continuation, a private
result cache and bounded pending-request coalescing with independent waiters;
contracts live in network-dns.md. The native UDP/TCP engine adapter and owner
coordinator, normal owner-loop wiring, asynchronous resolver descriptors and scoped
static policy, libc lookup, native tools and boot-policy integration are
implemented. Per-link routing/search are integrated. The DHCPv4 wire codec and
lease validation are implemented. Live DHCP, learned policy and IPv6 remain pending.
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
2. Native request FDs, internal UDP/TCP submission and scoped static controls are
   implemented; contracts live in network-dns.md. Boot-file/CLI policy plumbing
   is integrated; extend external/physical qualification without changing lookup authority.
3. Native UDP/TCP engines now run from normal owner loops with readiness
   interception, bounded turns and producer retirement. Host and controlled native
   UDP-to-TCP fallback pass. Extend external/physical transport qualification and
   detailed fairness/telemetry coverage; AAAA questions may use IPv4 transport.
4. Admission, completion, cache/coalescing and typed retry/selection/pending/cache/
   work controls, per-link routing and search are integrated. Add static-versus-
   learned contribution precedence with DHCP. Preserve exact view/configuration
   keys and frozen live-job snapshots.
5. Libc hosts/services, coupled A/AAAA search, reverse DNS, resolve and httpget are
   implemented; contracts are in network-addresses.md. Add AI_ADDRCONFIG without
   administrative admission, source-aware address sorting and local-domain policy.
   Native config is canonical; compatibility import/export remains explicit.
6. Controlled hostname downloads and provider restart are covered. Measure
   fairness and scaling, and extend qualification to external servers and
   physical links. DNSSEC, encrypted DNS, mDNS, LLMNR and server mode are
   outside the initial scope.

Adapt FreeBSD libc resolver algorithms and systemd-resolved's native/per-link
policy concepts, not their full execution environments. Existing source pin is
FreeBSD stable/15 `646a485c3b2f08906b3a75da656da3466438e758`; add exact source hashes,
licenses and adaptation ledgers before copying additional code.

## DNS policy decision

Matched-scope failure is definitive, as approved by the user: no automatic fallback
to general/less-specific servers. Implemented contracts and tests are documented
in network-dns.md; search negatives may advance explicit candidates, while scoped
searches never append an unmatched general tail. Remaining DNS work is source-family
inspection/address sorting, learned contribution precedence and broader physical,
external and scaling qualification.

## DHCP after DNS

Use the wire codec and lease rules in network-configuration.md to implement an
owner-local client state machine and interface-bound bootstrap traffic. Keep
ordinary socket admission intact. Connect discovery, request, renewal, rebinding,
expiry, conflict detection and release to link and timer events. Install
lease-owned address, route, MTU and DNS contributions atomically while preserving
static policy and contributions from other links.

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
