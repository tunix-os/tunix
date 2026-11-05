# N8 implementation plan

Working note, excluded from Doxygen. N8 is in progress, not runtime-enabled. Approved scope:
normal network startup, persistent static IPv4 configuration, typed management
and statistics, native utilities, and production-root qualification.

## Implementation order

1. Define versioned, bounded interface/address/route/neighbor/statistics records
   and independent inspect/configure authority. Target exact network-domain and
   provider generations; names and numeric IDs never grant authority. Preserve
   process-bound socket context and current scoped NIC delegation. Apply the
   approved live-state/restart policy below when wiring mutations.
2. Introduce immutable configuration generations and owner prepare/commit
   coordination. Validate and allocate before publication; packet processing
   reads owner-local snapshots, never a central configuration lock. Define
   failure/rollback and uncertain outcomes, queued TX retirement, and existing
   UDP/TCP behavior on address deletion, interface down and route replacement.
   Keep driver identity separate from its replaceable process incarnation.
3. Add a shared bounded parser for /etc/network/interfaces: auto, iface,
   loopback/static IPv4, address plus prefix/netmask, gateway. Reject unsupported
   directives and inconsistent configuration before applying anything. No shell
   hooks, DHCP, DNS or IPv6 in this stage. Stable device matching must refuse
   ambiguous identities instead of silently selecting a different NIC.
4. Build ifquery/ifup/ifdown and a native ip subset (link, addr, route, neigh)
   over the same typed API. Live edits do not rewrite persistent configuration.
   Support useful diagnostics, bounded snapshots and machine-readable output;
   ifconfig/route compatibility frontends can follow.
5. Integrate controlled network launch and configuration with init, embedded
   recovery and ext2 root. Ordinary applications inherit socket-use context;
   management authority stays separate. Publish readiness only after successful
   configuration. Missing devices/configuration and restart errors remain visible.
6. Qualify parser/error boundaries, capability confinement, configuration races,
   stale generations, partial preparation failure, owner quiescence and restart;
   then BIOS/UEFI, both IOMMUs, required/AUTO/masked waits, root utilities and
   sustained traffic/churn. Preserve existing N7 functional/performance gates.

## Findings from initial source review

The runtime still chooses physical addresses and /24 routes in Worker::select;
Internet Owner objects retain single-address state. RouteSnapshot already supplies
an immutable bounded route builder, including gateway and longest-prefix choice,
but it is not a live management publication protocol. The existing network
listener is supervisor-only control, not an administrative endpoint for ordinary
utilities. Reusing it without new admission would leak supervisor authority.

DatagramIds currently partitions the 16-bit IPv4 ID space among owners and permits
reuse only after a proven whole-egress fence plus 120 seconds. Its state belongs
to each Internet Owner. Merely recreating owners after address changes or service
restart would reset that state and allow old/new fragment trains to collide.
Existing isolated tests drain their peer; that does not justify normal deployment.

## Approved restart and address-lifetime policy

No keeper service or private restart-state file. network-srv owns its live
configuration and IPv4 ID state. Within a service lifetime, preserve allocation
history across address removal/re-addition, link down/up, route replacement and
Internet Owner reconstruction. Key history by network domain/source address;
moving the same address between interfaces must not create a fresh ID space.
Retain bounded tombstones until safely reusable; refuse changes on exhaustion
rather than evicting history early. Owner partition changes cannot reset issuance.

After loss of the service, use conservative recovery: establish that the old
incarnation cannot submit more TX and that all previously accepted egress has
retired, then impose the existing 120-second quiet period before issuing new
non-atomic IPv4 datagrams. Start the interval from proven egress retirement,
not crash detection. If retirement cannot be proved, retain/quarantine backing
and refuse takeover; elapsed time is not a DMA fence. Cold boot or any other
loss of allocation history uses the same conservative recovery principle.

This restriction applies to datagrams requiring IPv4 ID uniqueness. ARP and
atomic DF IPv4 traffic need not inherit that particular delay once the normal
ownership/configuration gates pass. Report recovery state and remaining quiet
time through management queries; do not silently reinterpret existing socket
fragmentation policy to bypass it. Existing sockets/direct mappings stay bound
to their original incarnation and do not transparently resume or replay work.

Normal ID-space exhaustion still uses the existing fence plus quiet-time rule.
This policy trades restart availability for a simpler lifetime model. It removes
the pending keeper architecture decision; N8 implementation may proceed.

## Implementation checkpoint

`internet/id_history.hpp` provides bounded owner-local source/domain history,
stable records across address re-admission and a one-shot proven-retirement
recovery gate. Sanitizer tests cover exhaustion, quiet-time boundaries, clock
regression and history loss. This foundation is not yet connected to runtime
Internet Owners. Their existing private allocators remain unchanged.

`configuration/interfaces.hpp` parses the static interfaces-file subset without
allocation or side effects. It bounds input to 16 KiB and 16 named stanzas, accepts
comments and CRLF, and rejects unsupported directives, duplicate declarations,
invalid masks/addresses and off-link gateways. Output is unchanged on failure.
Repeated address directives configure primary and secondary addresses in order;
each needs a CIDR prefix or an explicit netmask. Gateways may use any configured
on-link subnet. The parser enforces the current eight-address quota. `test-network-interfaces` covers the production
parser under ASan/UBSan, including truncated input and capacity boundaries.

Approved live address model: multiple IPv4 addresses per interface, with an
initial internal quota of eight. Enumeration and mutation ABI must not embed
that quota. ARP, ingress, source selection and removal cover secondary addresses. No kernel management ABI or live configuration publication has been
introduced yet. `ifquery` is implemented and installed through the shared
recovery/ext2 inventory. Mutation utilities, normal init integration and full
N8 VM qualification remain.

When wiring ID history, use an immutable partition layout for each domain/source,
independent of a NIC's queue count. The current runtime partitions per NIC group;
moving an address between NICs with different group counts must not alter the ID
partition or allow overlapping issuance. A changed layout requires the same
retirement and quiet-time proof as loss of history.

Routing snapshots and Internet Owners now support secondary addresses, including
ARP sender/reply selection, strong-host ingress, explicit bound sources and ICMP
response source preservation. Runtime workers use private sealed snapshots rather
than hard-coded /24 selection. Startup still builds the existing qualification
profile; this is not yet a normal boot configuration path or live mutation API.
Host tests cover different-subnet aliases, source binding, domain/generation/MTU
refusals, quota boundaries and removal in a replacement snapshot.

Validation at this checkpoint: ASan/UBSan Internet/parser/history/ifquery tests,
the root-image recovery-superset formatter test, native `test-userspace`, and
protected multi-NIC AMD-Vi/BIOS and VT-d/UEFI tests passed. These are regressions
and component coverage, not qualification of a completed live management path.
Required MWAITX, AUTO and masked service-execution profiles also passed. Doxygen
completed with zero warnings. No performance result is inferred from these runs.
