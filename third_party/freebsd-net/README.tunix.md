# FreeBSD network reference subset

N0 source acquisition for the native `network-srv` port. `sources.json` pins the
exact FreeBSD revision and SHA-256 of each unmodified file under `upstream/`.
Original copyright notices and license terms remain in each source file. This
subset is reference material, not a complete dependency closure or build input.
Native N3 Internet adaptations now use the reviewed protocol workflows; see
INTERNET-PORT.md for exact boundaries and deliberate changes.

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

N0 design closure is recorded in PORTING.md, DEPENDENCIES.md, OWNERSHIP.md and
UPSTREAM-REVIEW.md. `make test-network-contracts` also validates the internal wire
record drafts. No-op lock/epoch/timer adapters are forbidden. N1 runtime and N2
NIC transport are implemented; N3 qualification covers the Internet layer.
The N4 UDP/socket integration is documented in `docs/network-udp.md`; TCP remains N5.

DNS nameser/resolver references and native wire adaptations are recorded in
[DNS-PORT.md](DNS-PORT.md). Live resolver integration is still pending.
