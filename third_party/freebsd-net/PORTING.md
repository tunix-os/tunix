# N0 porting review ledger

N0 source-selection, N1 runtime foundations and N2 protected NIC transport are
implemented and qualified. N3 Internet owners are qualified through protected
NIC queues; normal boot Internet configuration remains N8. These records define the port boundaries and tests;
they do not authorize removing upstream synchronization before ownership has been
implemented and tested.

| N0 gate | Evidence and disposition |
| --- | --- |
| Source pin and licenses | sources.json fixes 22 original files and their hashes; original notices retained. netisr.c, tcp_syncache.c and cc_newreno.c identify BSD-2-Clause; other files identify BSD-3-Clause except ip_reass.c, whose three-condition initial notice supplies the classification. |
| Dependency/configuration boundary | dependencies.json classifies all 154 includes; DEPENDENCIES.md defines replacements/exclusions. No foreign headers are compiled unchanged, so transitive kernel include trees terminate at explicit native boundaries. Adding an unchanged upstream header reopens its transitive closure review. |
| Ownership and synchronization | OWNERSHIP.md records PCB publication, bind, packet/reassembly/SACK, output, timers, SYN cache, TIME_WAIT, UDP, ARP and ICMP contracts, lock ordering and teardown. Runtime proofs remain N1–N6 acceptance gates. |
| NIC transport contracts | userspace/services/network/nic_contract.hpp and nic-contract.md fix data/control layouts, setup/registration, identities, completion credit, drain/cancel and multi-driver retirement. |
| Socket broker contracts | socket_contract.hpp and socket-contract.md fix broker envelopes, typed addresses, operation arguments, commit points and offered-result acknowledgment. N4 implements the copied UDP broker; TCP operations remain N5 and direct shared adapters N6. N2 NIC endpoints remain separate. |
| Upstream fixes and limits | UPSTREAM-REVIEW.md records advisory/errata dispositions, ancestry checks and required regression cases. It is not a vulnerability-free certification. |

`make test-network-contracts` verifies source hashes and classification coverage,
runs provenance failure tests, and compiles wire layouts with native and host
headers. The source audit intentionally keeps dependency_closure_complete=false:
the **unmodified reference subset** is not a buildable FreeBSD dependency closure.
Its classified native replacement boundaries are the N0 deliverable, not an empty
header compatibility layer that makes foreign source appear compilable.

Native implementation may refine unpublished internal records, but must update
these contracts and layout checks together. A changed authority model, lifetime
policy or feature scope requires review. The native runtime and NIC transport do
not by themselves qualify protocol algorithms. N3 evidence and adaptation
boundaries are recorded in INTERNET-PORT.md and docs/network-internet.md; N4 adds qualified UDP/socket integration documented in docs/network-udp.md; N5
must separately qualify TCP.
