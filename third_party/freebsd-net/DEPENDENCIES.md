# Native dependency boundaries

`dependencies.json` classifies every direct include in the pinned 22-file subset.
The source audit rejects additions or removals without a matching policy update.
These categories specify replacements, not compiler include search paths. We are
porting protocol code: no foreign header in this snapshot is compiled unchanged.
Consequently transitive FreeBSD kernel header trees terminate at these explicit
native boundaries. Any later decision to compile an upstream header unchanged
reopens the closure review for that header and all its transitive includes.

| Category | Native contract |
| --- | --- |
| protocol-definition | Preserve wire constants, TCP sequence arithmetic, protocol fields and state transitions in reviewed native definitions. Do not import unrelated kernel members. C layouts are not public service ABI. |
| build-profile | Explicit IPv4/end-host profile; IPv6, SCTP, IPsec, kernel TLS, BOOTP, stealth, polling drivers and mbuf stress hooks disabled. RSS dispatch becomes native worker placement; rate-limit semantics remain. Conditional code must be removed or ported deliberately, not hidden with empty headers. |
| excluded | No bridge/VLAN, PF, CARP, tunnels, multicast routing, UDP-Lite, Fast Open, LRO/TOE or debugger implementation initially. Unsupported operations fail explicitly. Removing a hook cannot remove required packet validation or ownership cleanup. |
| authority | Replace FreeBSD jail/MAC/credential logic with admitted Tunix endpoint rights. No `prison_check`-style unconditional-success shims. Recheck operation authority at broker admission and preserve interface scope. |
| synchronization | Native owner confinement plus real short shared-table locks/pins. Epoch/SMR replacements must retain objects through preempted readers. Record every lock drop that crosses a fallible operation. |
| memory | Native segmented packets, bounded object pools and checked extents. Foreign physical pages, UMA and pmap never become service interfaces. Preserve external-buffer reference semantics and destructor ordering. |
| workers | Native threads, per-owner queues and admitted IRQ-backed driver connections. CPU numbers are placement hints, not logical owner IDs. No network service MMIO/DMA authority. |
| timers | Monotonic owner-local deadlines; generation-safe cancel plus drain. Keep TCP timer units explicit during conversion. hpts integration becomes native scheduling, not a global compatibility thread. |
| observation | Sharded counters and bounded native tracing/snapshots. Diagnostic removal cannot erase protocol branches or change input ownership. No FreeBSD sysctl filesystem. |
| configuration | Native startup/stop and immutable publication, one network domain initially. No SYSINIT/linker sets or loadable TCP/congestion modules. Optional observation hooks are explicitly absent, never security hooks. |
| primitives | Tunix integer/overflow/string/list/tree utilities. Preserve sequence wrap and fixed-point arithmetic semantics with differential cases. Intrusive nodes require owning references; removing list membership is not destruction. |
| crypto | Existing CSPRNG and consolidated algorithm area. Audit each MD5/SipHash call for purpose before selecting or replacing it; do not silently change a protocol MAC or derive secrets from clocks. |
| sockets | Kernel open-file identity and native service-owned socket buffers. No foreign `struct thread`, process credential pointer or socket pointer crosses IPC. Readiness is publication, not consumption. |
| interfaces | Native interface incarnations, route snapshots, scoped neighbor keys and source selection. Foreign ifnet/FIB objects remain reference material. Preserve MTU, output-error and packet-consumption contracts. |
| checksum | Portable checked checksum baseline, later capability-selected implementations; no dependence on FreeBSD machine headers. Include odd-length/chained-buffer tests. |

## Configuration review obligations

The baseline preserves TCP ECN, SACK, window scaling and timestamp processing
when negotiated; omission of a helper requires an explicit protocol decision.
TCP congestion-control module plumbing is replaced by a fixed NewReno selection,
not disabled congestion control. Local multicast/broadcast input policy must be
explicit even without IGMP or multicast routing. IPv4 options are validated before
unsupported option behavior is selected. Source-route forwarding stays disabled.

This closes include-name classification at native replacement boundaries, not
symbol/call-graph or implementation correctness. Those remain tracked in PORTING.md.
The reference subset is not advertised as compilable or a complete source import.
