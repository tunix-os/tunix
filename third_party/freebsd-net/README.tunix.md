# FreeBSD network reference subset

N0 source acquisition for the native `network-srv` port. `sources.json` pins the
exact FreeBSD revision and SHA-256 of each unmodified file under `upstream/`.
Original copyright notices and license terms remain in each source file. This
subset is reference material, not a complete dependency closure or build input.
No FreeBSD network code is linked into Tunix yet.

Run `make test-network-source-audit` to verify provenance and generate a direct
include inventory under BUILD_DIR. Conditional includes are retained; the report
is not a substitute for configuration, call-graph or synchronization review.
Do not silently edit these upstream references. Native adaptation belongs under
userspace/services/network with original paths/revisions documented per ported
file; additions to this subset need explicit manifest entries and notice review.

Initial review boundaries:

| Reference | Native work required |
| --- | --- |
| TCP input/output, reassembly, SACK, TIME_WAIT | Preserve protocol state transitions; identify every PCB/socket access and ownership rule |
| TCP timers and syncache | Owner-local deadlines, cancellation/drain, backlog allocation and CSPRNG integration |
| TCP/UDP user requests | Native socket broker and completion semantics; no foreign process/credential structures in the ABI |
| IPv4 input/output, ICMP, reassembly, ARP | Native interface/route/neighbor identity, bounded fragments and multihomed source selection |
| in_pcb | Sharded lookup/bind admission; preserve locks, references and SMR lifetime until native replacements are proved |
| mbuf | Segmented packet operations, reference lifetime and bounded allocation without importing UMA |
| netisr | Flow ordering and placement reference for native workers, not a kernel dispatch implementation to copy wholesale |
| NewReno | Preserve congestion-control behavior behind an internal native interface |

Remaining N0 work: transitive dependency/configuration closure, per-file license
inventory, upstream-fix review, per-call synchronization ledger, and exact versioned
socket/NIC SQ/CQ layouts with transition tables. Do not use no-op lock/epoch/timer
adapters to make the reference code compile. See docs/network-service-plan.md for
N0–N8 and the separate multi-driver authority/retirement requirements.
