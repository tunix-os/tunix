# Native FreeBSD-derived network service implementation plan

The next runtime/DNS/DHCP/IPv6 work is tracked in
[network-expansion-plan.md](network-expansion-plan.md).

Status: N0–N8 are implemented within their documented bounded profiles.
N8 administration and deployment contracts live in `docs/network-configuration.md`.
N7 contracts and measurements live in `docs/network-runtime.md`,
`docs/network-direct.md`, `docs/nic.md` and `docs/network-benchmark.md`; the approved
affinity and future taskset policy are in `docs/thread-affinity.md`.
The implementation follows the approved many-owner FreeBSD-derived direction,
replacing the initial lwIP proposal. Stages 0–5 of libc work remain independent.

## Scope and source strategy

Port selected FreeBSD protocol implementations to native Tunix interfaces. Keep
proven wire/state-machine logic recognizable; replace its execution environment.
This is neither a generic FreeBSD kernel emulator nor a new TCP implementation
merely inspired by FreeBSD. Imported C can remain C behind narrow C interfaces;
new runtime/ownership code can use freestanding C++20.

The reviewed FreeBSD stable/15 reference is pinned at
`646a485c3b2f08906b3a75da656da3466438e758`. N0 records its fixes, dependency
boundaries and individual source licenses; never track an untested moving HEAD.
Retain copyright notices and exact original paths/hashes, a minimal build
manifest, and a reviewable series of native-port changes. Track relevant upstream
security fixes after import. Do not mix Linux and FreeBSD TCP implementations.

Initial functional scope:

- Ethernet integration, ARP, IPv4, unicast UDP/TCP and loopback.
- ICMP echo/reply and the error handling required for transport correctness,
  including validated quoted packets and path-MTU discovery.
- Static interface addresses, connected routes and a default gateway. Initial
  operation is an end host; packet forwarding is disabled.
- Bounded IPv4 fragment reassembly and output fragmentation where permitted,
  checksums, length/option validation, TTL/MTU handling and malformed input policy.
- TCP connect/listen/accept, sequence/window rules, retransmission and persist
  timers, congestion control, half-close/reset, TIME_WAIT and backlog protection.
  Preserve standard window scaling, timestamps/PAWS and SACK behavior where
  supported by the imported baseline. Start with FreeBSD NewReno; preserve a
  congestion-control boundary for later algorithms.

Excluded initially: IPv6 packets, PF/IPFW, NAT, IPsec, tunnels, multicast routing,
IGMP, bridging, DHCP, DNS, dynamic routing, general raw sockets and TCP offload.
DNS was excluded from this initial transport stage; its implemented interfaces
and remaining expansion work are in network-dns.md and network-expansion-plan.md.
Protocol-required
input validation and bounded abuse resistance are not optional firewall features.
Unsupported IP options need an explicit standards-based reject/ignore policy;
compiling out an extension must never bypass validation or required errors.

## Division of responsibility

| Component | Owns |
| --- | --- |
| Kernel | Process/FD authority, provider bindings, mapping retirement, readiness, mediated I/O, device/IOMMU grants |
| `NIC driver` | Hardware RX/TX descriptors, MMIO/DMA/IRQ, completion and safe buffer retirement |
| `network-srv` | Packet buffers, interfaces/routes/neighbors, protocol state, socket buffers and worker placement |
| Libc | POSIX-facing socket functions, native service dispatch, checked application copies and fallback |

The signed network role receives explicit per-instance NIC connection capabilities; it does
not receive MMIO/DMA authority. Replace the NIC endpoint's UID-0 client check with
admitted scoped delegation, preserving controlled launch and incarnation checks.
Separate ordinary socket-use authority from interface configuration and raw-frame
authority. Define process-default socket access through existing launch/capability
machinery; ordinary `socket()` must not require an application-specific IPC API.
Use an opaque network-domain identity internally, but implement only one domain
initially. Mount namespace membership does not grant or isolate network access.
One network domain can contain multiple interfaces and multiple NIC drivers;
it is unrelated to an IOMMU translation domain.

### Multiple NIC drivers from the beginning

`network-srv` manages a collection of independently admitted driver connections,
not a singleton `ethernet` endpoint. Start with one driver instance per admitted
card/device bundle, allowing different driver executables and queue capabilities.
Keep driver, interface, queue and DMA-domain identities separate so a future
multiport driver need not pretend to be several processes.

- **Identity and authority:** each driver has its own controlled instance,
  supervision handles, connect scope and resource grant. Each interface has a
  network-service-owned identity plus an attachment generation bound to the
  driver incarnation. Human-readable names are labels, not authority. Derive
  ingress identity from the admitted connection, never an untrusted packet field.
  Old SQEs/CQEs cannot target a replacement or another interface.
- **Independent transport:** negotiate SQ/CQ groups, pools, MTU, offloads and
  RSS separately for every driver attachment. Use separate cross-trust events,
  descriptor mappings and buffer leases; one driver cannot access another's
  pools. Network workers may serve several interfaces without combining their
  capabilities or writable peer notification state. Schedule fairly across
  attachments with per-interface credits and quotas plus aggregate service caps.
- **DMA isolation:** the kernel retains actual device/group/domain ownership.
  Different IOMMU domains may use the same translation engine; different PCI
  functions are not automatically independently assignable. Preserve whole-group
  admission and shared reset-scope constraints. Never reuse a DMA address or
  device grant across attachments because their registered buffer IDs match.
- **Routing:** interface/address configuration and route selection choose a live
  egress attachment and source address. Neighbor entries include interface identity;
  identical neighbor IPs on different links must not alias. Route snapshots and
  caches retain attachment generations. Specify local-address ingress policy,
  route precedence and source selection explicitly for multihomed hosts. TCP flow
  ownership stays independent of which NIC carries traffic. Forwarding/bridging
  remain disabled; multiple cards do not implicitly enable either.
- **Loss and replacement:** close only the affected attachment, withdraw its
  routes/neighbor state and retire its queues. Other drivers continue unless the
  kernel reports a shared reset/IOMMU containment scope requiring wider shutdown.
  Existing sockets follow explicit link-error, timeout and route-revalidation
  rules; do not promise transparent TCP recovery or replay uncertain TX requests.
  Replacement requires fresh admission and a new generation, with old quarantined
  backing still charged until retirement is proved.

N2 now has bounded two-NIC admission, exact-device supervision and per-device
retained-instance/replacement headroom, qualified through copied and shared endpoints. Retained
old instances cannot evade quotas; one quarantined device must not consume another
device's reserved restart budget. Boot with at least two NICs and independent
drivers, exercise concurrent traffic, then kill/restart one while verifying the
other continues.

Test wrong-interface tokens, cross-pool IDs, starvation and late
completions. Cover distinct DMA domains on one IOMMU engine and the existing
multi-engine fixtures where applicable, under both AMD and Intel backends.
N3 adds multihomed route/ARP isolation tests; N7 includes mixed queue counts and
driver capabilities. This includes driver loss/replacement, not general PCI hotplug.

Each application socket remains a real kernel open-file description. Do not put
TCP in the kernel or allocate one kernel transport per TCP packet. The kernel
validates identity, rights, bounds and lifetime; the service owns TCP semantics.
Broker pools, direct-binding quotas and readiness publication must be audited
against realistic connection counts, rather than inheriting echo-fixture limits.

N7 adds bounded segmented descriptor/broker storage and process/provider queue
groups; current limits and retirement contracts live in [direct sockets](network-direct.md)
and [UDP sockets](network-udp.md). Keep close/dup/fork/poll regression coverage
and the shared retained-region/byte budgets documented in
[service dispatch](service-dispatch.md). Group membership must never authorize an
arbitrary socket ID; individually admitted rights remain authoritative.

## Execution and concurrency

Use multiple long-lived worker threads, selected from available CPUs/topology,
with stable **logical** shard identities. Scheduler migration must not change
connection ownership. Affinity is a locality optimization, not correctness.

- Each established TCP connection has one owner. Packets, application commands,
  timer expiry, ICMP errors and closure reach that owner's queue. Different
  connections execute concurrently without a stack-wide mutex or dispatcher.
- UDP socket receive state also has one owner, including an unconnected socket
  receiving many flows. This avoids concurrently mutating one datagram queue.
  A single hot socket/flow remains bounded by one owner; many-flow scalability
  does not imply linear speedup of one TCP connection.
- Use sharded lookup/bind tables with keyed hashes. Port reservation and bind
  conflicts must be atomic across shards. Wildcard listeners have immutable
  publication records, distributed SYN handling and bounded accept queues;
  protocol work for every new connection must not run on one listener thread.
- Explicit socket-to-owner lookup handles outbound ephemeral ports and accepted
  sockets. An RSS hash is a placement hint, not authority or proof of ownership.
- Fragment queues use interface/domain/source/destination/protocol/IP-ID keys,
  since later fragments have no transport ports. Reassemble on a designated
  owner, then dispatch the complete packet to its transport owner. Bound memory,
  lifetime, overlap handling and per-turn work before allocation.
- ARP/neighbor updates and route changes use sharded mutable state or immutable
  snapshots. Established traffic must not visit a central configuration thread.
  Bound unresolved-neighbor queues and share/coalesce probes without a global lock.
- Each worker has timers, packet/control queues, completion credits, allocator
  caches and counters. Budget RX, TX, client work and timers fairly so a packet
  flood cannot starve ACKs, cleanup or configuration work.

The first runtime test must run multiple owners. A single-worker mode is useful
for deterministic comparison only. Configure worker count at startup; live flow
migration and worker hot-removal are deferred until they have a drain/transfer
protocol. Do not work-steal arbitrary packets or timer callbacks between owners.
Benchmark CPU/LLC placement, batches and SMT use before choosing defaults.

## Native adaptation and reclamation

| FreeBSD facility | Tunix implementation strategy |
| --- | --- |
| mbuf chains/clusters | Native segmented packet buffers and bounded pools; preserve required operations through a small internal adapter |
| UMA/malloc classes | Per-worker caches, batched remote frees and explicit service/process quotas; no sleeping allocation in a protocol callback |
| inpcb/tcpcb and socket buffers | Retain protocol fields/algorithms; native endpoint identity and owner routing replace foreign process/socket glue |
| netisr/RSS dispatch | Native packet and command queues, software classification and negotiated hardware queue hints |
| callout timers | Owner-local monotonic deadlines, generation-checked cancellation, explicit drain before reclamation |
| mutex/rwlock/epoch/SMR | Real native synchronization and service-local safe reclamation, preserving each call site's lifetime contract |
| ifnet/routes/VNET | Native interface and route objects plus an explicit network-domain reference |
| sleep/wakeup/selwakeup | Asynchronous service requests, native completion events and kernel-backed FD readiness |
| sysctl/statistics/random | Typed management snapshots, sharded counters and existing CSPRNG/crypto interfaces |

Keep narrow compatibility names where they minimize algorithm churn. Every such
adapter must define its execution, allocation and lifetime contract. Do not turn
locks, epoch sections, assertions or callout drains into no-op macros to get a
build. Maintain a dependency ledger classifying each replacement as native,
retained, explicitly unsupported, or unreachable under a tested configuration.

Owner-local objects need no cross-worker mutation; imported locks can become
owner assertions only after all access paths are proven confined. Shared lookup
and route publications require real locks or a tested read-side reclamation
scheme. Start with short sharded locks and pins where adequate; add local epochs
for demonstrably hot read-mostly tables, not a global Tunix RCU project. Retired
objects cannot be freed while a preempted reader can still access them. Do not
hold read epochs across IPC/parking; bound retired bytes and backpressure updates
if readers stall. Generation tokens never substitute for memory-lifetime pins.

## Packet transport and fast paths

The current NIC service has one client, blocking RECEIVE and one outstanding TX.
That is a functional fixture, not an acceptable final transport for this project.
Replace per-frame request/reply with negotiated RX/TX submission/completion rings,
credits and batched notifications; retain the copied protocol for diagnostics.
Multiple in-flight TX buffers and continuous RX must progress independently.

### io_uring-inspired submission and completion

Use io_uring's separation of submission, asynchronous execution and tagged
completion as a design reference. These are native userspace-to-userspace rings
between `network-srv` and `NIC driver`, not Linux io_uring ABI compatibility or a
general syscall-submission facility. Kernel mediation admits capabilities,
mappings and retirement; it is not required for every active-path packet.

- **Queue topology:** separate RX and TX SQ/CQ lanes per negotiated queue group.
  Each ring has one designated producer and consumer; multiple network workers
  use separate groups or explicit local aggregation. Avoid one global MPMC ring.
  Queue counts can differ from hardware queues; the driver owns arbitration.
- **Registration:** enroll bounded shared buffer pools once, then submit buffer
  IDs, generations, offsets and lengths. No peer virtual addresses or caller-chosen
  DMA addresses appear in SQEs. Registration and device DMA admission are separate.
- **Requests:** TX_SEND supplies a complete Ethernet frame; RX_POST supplies one
  empty buffer lease. SQEs include versioned operation/flags, an incarnation-bound
  nonreused request identity and an opaque correlation cookie. The cookie grants
  no authority and need not be unique. Scatter/gather is a separately negotiated
  extension; start with one registered buffer per frame.
- **RX ownership:** driver ownership starts on posting. A successful RX CQE
  returns the buffer with actual length and validated metadata. The network worker
  consumes it, then posts a fresh lease to replenish credits. Batch posting gives
  continuous receive without a blocking receive RPC or initial multishot contract.
- **TX ownership:** the sender retains backing but cannot reuse/mutate the leased
  bytes until terminal completion. Initial success means the hardware descriptor
  completed and the driver no longer accesses that lease, not remote receipt or
  a TCP acknowledgment. Early release and zero-copy notification semantics remain
  future explicit extensions; socket send acceptance is a different operation.
- **Completion:** CQEs carry request identity/cookie, buffer generation, result,
  byte count and flags. Match by identity, never submission order. While the queue
  remains healthy, each consumed valid SQE has exactly one terminal CQE, including
  rejection/cancellation. Do not skip successful CQEs or introduce multishot
  completions initially. Preserve per-flow TX enqueue order separately from CQ
  ordering; owner serialization supplies socket stream ordering above this layer.
- **Backpressure:** reserve private request state and CQ capacity before consuming
  submissions. A full CQ stops new admission; it never overwrites unread entries
  or loses buffer returns. RX credit starvation retains completions in the bounded
  private hardware ring without blocking TX or control progress; absent/closing
  lanes drain and count drops. Finite hardware rings can still overflow. Reserve control/cancellation capacity so empty
  RX credits or a saturated data queue cannot prevent shutdown.
- **Publication and notification:** publish batches with release/acquire ordering,
  cache-line-separated indices and checked occupancy arithmetic. Snapshot and
  validate peer entries into private state; peer-written counters cannot authorize
  out-of-bounds reads. Reuse per-connection admitted events, arm/recheck before
  parking and coalesce kicks. Hardware waits stay optional; no dedicated perpetual
  SQ polling thread or syscall per packet is required by the protocol.
- **Cancellation and retirement:** identify the exact target request; cancellation
  acknowledgment is distinct from the target's terminal result. Cancellation can
  race with completion and cannot retract an already transmitted frame. Timeout
  alone does not return buffer ownership. Queue loss closes the incarnation and
  exposes unknown outcomes through the existing control lifetime, rather than
  inventing successful CQEs. Stop admission, drain/cancel safe work, revoke CPU
  mappings and prove DMA retirement before recycling backing; retain uncertain
  backing under quarantine. Old completions cannot attach to a restarted queue.

N0 specifies exact layouts, queue-size/counter-wrap rules and transition tables.
N1 tests the queue engine with forced races; N2 qualifies it against the actual
driver. Cover out-of-order/duplicate/stale CQEs, malformed SQEs, full CQ, RX buffer
exhaustion, batch wraparound, lost-wakeup races, cancellation versus completion,
and peer death with in-flight DMA. Reuse proven Tunix queue/lifetime utilities
where their contracts fit; common SQ/CQ vocabulary does not imply identical
storage flush, network send or DMA-retirement semantics.

### Buffer isolation and hardware integration

Use separate descriptor/control pages with directional mapping permissions.
Copy/validate peer-controlled descriptors before use; validate buffer IDs,
generations, lengths, offsets, ownership transitions and credit counts. Packet
metadata becomes private validated state before parsing. Define payload mutation
rules explicitly; ownership flags alone cannot make hostile shared bytes immutable.

Initially copy RX from the DMA arena into a service transport pool and copy TX
into driver-owned DMA buffers. Applications never map DMA or a cross-client packet
pool. App writes are copied into network-owned immutable retransmission storage
before acceptance. Later zero-copy requires enforced page ownership and proven
completion/retirement; it is not implied by using shared memory.

Support queue-count/MTU/checksum/RSS capability negotiation, with software checksums
and classification always available. Hardware hash/checksum metadata is usable
only from a reviewed driver with its exact semantics validated. RSS and hardware
queues should align with owner shards; software handoff covers mismatches.

Private owner-to-owner packet lanes serve steady traffic from an inline ring.
Bursts grow ordered overflow in chunks. Payload retains its existing owner/socket
charge, while the spill backing uses the separate, tunable
`net.service.packet_handoff_bytes` allowance. It defaults to storage for approximately
1,000 handoff records per logical worker, based on Linux's per-CPU input backlog
default. Aggregate byte funding is separate from each lane or its drain quota.

A reduction prevents new funding without dropping accepted records. A lane that
has spilled can retain its final chunk for future traffic. TCP retains a rejected
handoff in its existing retry backlog when funding fails. UDP and lossy hints keep
their existing refusal semantics. Copied commands and NIC SQ/CQ retain their own
backpressure contracts.
[Linux backlog default](https://github.com/torvalds/linux/blob/v6.12/net/core/hotdata.c)


Existing e1000e validates the single-queue fallback. The signed `virtio-net-drv`
now selects the reviewed modern virtio backend from its kernel grant, with
protected multiqueue DMA/MSI-X setup and isolation/retirement tests. The pinned
whole-service harness measures this path with real multiqueue TAPs; it introduces
no host NIC bypass or DPDK dependency. Physical NIC support remains separately
qualified.

Use libc IFUNC primitives for copies. Add checksum/hash/batch optimizations only
with scalar reference tests, guard-page coverage and measured wins. BMI/AVX2 and
optional AVX-512 are selected by qualified capabilities and workload; neither
wide SIMD nor prefetch is automatically beneficial. Cache flushes are not normal
DMA synchronization on coherent x86. Preserve release/acquire and device ordering.
Idle workers use qualified WAITPKG/MWAITX then kernel parking with existing event
contracts; no permanently spinning worker per CPU by default.

## Socket and service semantics

Expose socket/bind/connect/listen/accept/accept4, send/recv/sendmsg/recvmsg,
shutdown, endpoint names, reviewed options, read/write/vector I/O and poll/select.
Specify nonblocking connect, SO_ERROR, EOF versus reset, UDP atomicity/truncation,
MSG_PEEK, SIGPIPE/MSG_NOSIGNAL, timeout and EINTR behavior. Keep explicit errors for
unsupported options; do not claim full POSIX compatibility from these entry points.

Reuse process-bound direct bindings and common libc dispatch. Bulk work can go
directly over admitted shared buffers; setup, rights and revocation stay kernel
mediated. Cross-process CLONE_VM/CLONE_FILES remains on the mediated path under
existing policy. Preserve dup/fork/exec/SCM_RIGHTS sharing of the underlying socket.

Cancellation distinguishes unpublished, accepted and unknown outcomes. A send's
success means bytes accepted under socket semantics, not peer acknowledgment.
Never replay an uncertain send/connect or cancel bytes already accepted by TCP.
Read copyout/ACK failures preserve the existing checked-copy outcome contract.
Close detaches the FD while protocol-owned FIN/TIME_WAIT/retransmit objects may
persist under bounded quotas. Provider death gives defined terminal errors; a
replacement instance cannot inherit old socket identity or silently reconnect it.
Reserve completion/retirement capacity before accepting work, including at OOM.

## Implementation milestones

N0 is complete as a source-selection and native contract design stage. The pinned
22-file reference subset, all 154 direct include classifications, ownership ledger,
upstream review and exact NIC/socket record drafts are indexed by
`third_party/freebsd-net/PORTING.md`. `make test-network-contracts` checks hashes,
classification drift and native/host wire layouts. Native Internet adaptations
are mapped to that source in `third_party/freebsd-net/INTERNET-PORT.md`.

N1 is complete as a private runtime foundation: bounded ownership-transfer queues,
reserved completion credits, sharded immutable packet pins with owner reclamation,
and indexed owner timers. The two-owner virtual-clock harness exercises exhaustion,
stale identities, retained readers and allocation-free shutdown. Contracts and
limits live in `docs/network-runtime.md`; N1 itself starts no service or NIC traffic. Validation passed host ASan/UBSan and ThreadSanitizer, the full host suite,
native userspace tests, BIOS required-MWAITX/AUTO/masked service profiles and UEFI
required-MWAITX service execution on the 9950X. This is functional coverage, not
network throughput evidence. N2 supplies the protected NIC transport; N3 connects
private protocol owners to it.

N2 is complete. Controlled role-8 launch and explicit live-process re-delegation
bind independent NIC scopes to exact process/image/provider identities. Kernel
CREATE/ATTACH supplies six protected objects per SQ/CQ lane; SETUP transfers no
object handles, preserving the four-descriptor ancillary limit. Shared packet
registration, bounded asynchronous RX/TX, cancellation, deferred drain, close and
statistics are integrated with the e1000e descriptor engine. Each interface has
one owner and four hardware TX slots; ordinary normal boot still runs no Internet
stack. Contracts, bounds and lifecycle rules are consolidated in `docs/nic.md`.

The N2 acceptance matrix passed BIOS/UEFI on AMD-Vi and VT-d, each with one and two
IOMMU engines. Every run validated 160 shared frames, 20 starvation frames and 80
copied frames, foreign-interface rejection, failed-export rollback beyond the
object budget, full CQ, committed/queued cancellation, delayed-consumer drain,
forced peer loss with concurrent unaffected traffic, and fresh replacement.

Host
ASan/UBSan covers the production control/owner loop and packet state machines;
ThreadSanitizer covers the concurrent ring/runtime fixtures. Native userspace,
required-MWAITX/AUTO/masked waits, UEFI required-MWAITX, stream-service and legacy
NIC regressions also passed. This is functional KVM evidence on the 9950X, not
physical NIC qualification or a throughput/scaling measurement.

N3 is complete within its bounded end-host profile: Ethernet/ARP/IPv4, static
multihomed route/source selection, loopback, ICMP echo/error/PMTU, output
fragmentation and timed reassembly. Single-owner interface state is connected to
protected NIC RX/TX queues with private snapshots and explicit lease retirement.
Contracts, resource limits, source-route policy and the conservative non-DF ID
reuse guard are documented in [Internet layer](network-internet.md).

Qualification passed the full host suite with ASan/UBSan and native userspace
protocol tests. The eight-profile BIOS/UEFI × AMD-Vi/VT-d × one/two-engine matrix
checks five independent Internet sessions per run alongside all N2 traffic,
restart and loss gates. The independent peer validates wire bytes, malformed
quotes, PMTU, reversed input fragments, fragmented echo output and ICMP errors;
host virtual-clock tests cover loss, overlap, expiry, floods and exhaustion.

Required-MWAITX/AUTO/masked service execution and UEFI required-MWAITX also
passed; Doxygen reports zero warnings. This is functional KVM coverage on the
9950X, not physical NIC or scaling evidence.
Normal boot Internet configuration is documented in `docs/network-configuration.md`;
N7 measurements are recorded in `docs/network-benchmark.md`. N5 supplies TCP below.

N4 implements process-bound network contexts inherited across fork/exec, native
socket FDs, copied kernel/provider brokerage, bounded UDP queues and POSIX-oriented
libc calls. The user approved single-task context changes and exact provider
identity; old sockets never retarget after restart. Two socket owners share a
port-sharded registry and use separate SPSC lanes to either NIC owner. Receive,
SO_ERROR and CREATE publication use explicit offers with ACK/cancel. Contracts,
limits and test targets are consolidated in [UDP sockets](network-udp.md).

The live fixture covers both NICs, local delivery, partial copy failures,
readiness, timeouts, rights transfer, fork/exec, quota recovery and failed FD
publication. Normal boot address/service configuration is implemented; there is no
implicit global provider. The bounded copied broker and one-millisecond service
idle loop are functional foundations, not N7 scalability measurements.

N4 qualification passed the full host suite, UDP ASan/UBSan and ThreadSanitizer,
native userspace, required-MWAITX/AUTO/masked service execution, UEFI
required-MWAITX and the stream-service regression. All eight BIOS/UEFI ×
AMD-Vi/VT-d × one/two-engine runs passed, each with nine independently checked
UDP datagrams including bidirectional fragmentation and empty payloads, alongside
the N2/N3 gates. Doxygen reports zero warnings. Evidence is functional KVM
coverage on the 9950X; physical networking and throughput are not claimed.

N5 implements FreeBSD-derived TCP wire/state/recovery logic with prepaid stream
buffers, bounded SYN admission, NewReno, negotiated timestamps/scaling/SACK hints,
and native connect/listen/accept/accept4. Copyout and FD publication commit through
transactional offers; protocol storage survives FD release until safe retirement.
Contracts, exact feature limits and reference substitutions live in
[TCP](network-tcp.md) and `third_party/freebsd-net/TCP-PORT.md`.

Qualification passed host ASan/UBSan, native userspace and the eight BIOS/UEFI ×
AMD-Vi/VT-d × one/two-engine profiles, preserving all earlier NIC/Internet/UDP gates.
The independent wire peer exercises loss, SACK, reordered payload and sequence
wrap; real Linux and checksum-pinned FreeBSD 15.0-RELEASE peers exchange validated
streams across both interfaces and service replacement. Required-MWAITX/AUTO/masked
service execution, UEFI service launch and stream-service regressions also pass.
Fixed buffers, bounded cache/backlog, copied brokerage and the idle polling loop
are explicit limits, not scalable throughput evidence. Scaling measurements are
documented separately; N6 supplies the direct adapter below.

N6 adds the built-in socket adapter, common process-bound network mapping pool,
owner-side private snapshots and four-chunk TCP write batches. Receive offers
include checked payload/address/header copies; cancellation preserves data only
on confirmation, and unknown published operations never replay. Large UDP sends
and receive buffers retain the copied path without added truncation. Kernel-only
attachment stamps identities and rights; provider unbinding closes mappings before
owner destruction. Contracts and exact limits live in [Direct socket I/O](network-direct.md).

N6 qualification passed the full host suite; all eight BIOS/UEFI × AMD-Vi/VT-d ×
one/two-engine network profiles; Linux and pinned FreeBSD peers; native userspace;
required-MWAITX/AUTO/masked waits; BIOS/UEFI stream and UEFI service launch; USB shell
on both IOMMUs; and writable ext2-root boot. Live tests require actual shared
sequence progress and four-chunk TCP completion, including failed copies, raw fork,
shared VM/files, rights, competing copied controls and paused-provider no-replay.
Doxygen builds without warnings. This is functional coverage, not N7 throughput
or physical NIC qualification.

Each milestone ends with tests, concise contract documentation and a reviewable
commit. Integration work is intentionally larger than the earlier Stage 6 plan.

| Stage | Deliverable | Acceptance gate |
| --- | --- | --- |
| N0: source and contracts | Exact FreeBSD source set, provenance, dependency/lock ledger, socket and SQ/CQ ABI contracts | No fake synchronization stubs; buffer ownership/completion transitions and omitted-feature boundaries reviewed |
| N1: concurrent runtime | Multi-owner queues, packet pools, timers, allocation and reclamation, virtual clock harness | ASan/UBSan and supported host race tests; forced scheduling, OOM, stale IDs and shutdown; at least two active owners |
| N2: NIC transport | Multi-instance driver admission/delegation, per-interface io_uring-inspired RX/TX SQ/CQ lanes, registered buffers and asynchronous e1000e | Two concurrent NIC drivers; independent crash/restart, cross-interface token rejection, full CQ, RX starvation, cancellation races and retirement under both IOMMUs |
| N3: Internet layer | ARP, IPv4, ICMP, multihomed routes and loopback | Route/source selection and per-interface ARP isolation; real peer echo/error tests, MTU, fragment loss/overlap/timeout, malformed options and bounded flood behavior |
| N4: UDP and socket broker | Native socket FDs, capacity/quota work, binding, datagrams, readiness and libc wrappers | Multi-owner live UDP; cross-shard bind conflicts, truncation, poll races, rights, fork/exec/transfer and partial copy failures |
| N5: TCP port | FreeBSD state machine, input/output/reassembly, timers, syncache/backlog protection, NewReno and BSD socket behavior | Scripted wire/time tests plus Linux/FreeBSD peers: loss, reorder, wrap, zero windows, half-close, reset, simultaneous close and TIME_WAIT |
| N6: direct application I/O | General socket adapter, batched shared data path, bounded cancellation and provider loss | Mediated/direct equivalence; shared-VM fallback; hostile mappings, signals, competing close and no replay of unknown effects |
| N7: scaling and optimization | Multiqueue virtual NIC, RSS/software steering, placement and measured checksum/batch tuning | 1/2/4/8+ workers, same/split LLC and SMT comparisons; separate NIC/stack/application bottlenecks; no central packet lock |
| N8: system qualification | Normal boot/configuration, typed statistics, utilities and production root integration | BIOS/UEFI, both IOMMUs, required/AUTO/masked waits, long connection churn and bounded resource recovery |

Use a deterministic virtual clock and packet injection harness from N1 onward.
Adapt packetdrill-style scenarios to native socket APIs; do not assume an existing
Linux harness runs unchanged. Pin reference OS versions. Compare standards-based
outcomes rather than identical timing or implementation-specific packet choices.
TCP congestion/recovery and hostile-state tests are release gates, not later polish.

Measure connections/sec, packets/sec, goodput, p50/p99 latency, scheduled CPU time,
cross-owner handoffs, queue occupancy/drops, timer lateness and retained memory.
Single queue and single TCP-flow results cannot establish many-flow scalability.
Run pinned performance VMs sequentially, without builds; record host load and
placement. N7 addresses serialized admission/lookup with distributed SYN ownership,
sharded established lookup, bounded segment growth and fair broker selection.
Remaining measured notification costs are documented in network-benchmark.md.
Do not extrapolate line rate or many-core scaling beyond those measurements.

## Source references

- [Upstream io_uring(7)](https://github.com/axboe/liburing/blob/master/man/io_uring.7): SQ/CQ, batching, correlation and completion ordering; design reference, not a Tunix ABI promise.
- [FreeBSD netisr(9)](https://man.freebsd.org/cgi/man.cgi?query=netisr&sektion=9): flow-aware multiprocessor dispatch.
- [FreeBSD in_pcb.h](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/in_pcb.h): PCB lookup, locks and SMR contracts.
- [FreeBSD epoch(9)](https://man.freebsd.org/cgi/man.cgi?query=epoch&sektion=9): reclamation and preemption caveats.
- [TCP input](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/tcp_input.c), [timers](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/tcp_timer.c), [syncache](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/tcp_syncache.c), [NewReno](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/cc/cc_newreno.c) and [IPv4 reassembly](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/ip_reass.c).

Flow-owner execution and the native service split above are Tunix design proposals,
not claims that FreeBSD implements precisely this architecture. Source references
support the imported algorithms/contracts; qualification must cover the modified
Tunix execution environment independently.
