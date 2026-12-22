# Network owner-runtime foundations

See [Internet layer](network-internet.md) for N3 protocol owners, routing and
protected NIC integration.

The shared orchestrator is `userspace/services/network/runtime/service.hpp`.
It integrates the UDP/TCP protocol modules, direct application I/O, protected NIC
transport, configuration and receive-buffer refill. `main.cpp` owns startup and
the external supervisor; the runtime owns its dispatcher, packet owners and one
receive-pool refiller. All ordinary threads are scheduler managed. Startup
selects a power-of-two count of logical socket owners. The IPv4 ID partition
geometry bounds the configured count at 65,536. Effective thread and memory
admission remains subject to the guest's resources. Worker counts stay fixed
for a provider incarnation. The AMD UEFI NIC suite exercises 32 logical
owners with eight vCPUs.

Cross-owner packet queues allocate on first publication. A producer funds
only its used destination lanes, and consumers acquire the published queue
address without allocating or taking a queue-publication lock. The broker
coalesces direct hints in a provider-local FIFO, with an inline mask return for
small layouts and batches of owner numbers for larger layouts.

IPv4 loopback output uses the sending owner's deferred queue. Only routes
through a NIC consult its queue-group table. The NIC delegation fixture checks
TCP connections and UDP delivery with zero delegated NICs.

At reconfiguration and shutdown, each consumer returns both queued packets
and packets already taken for retry. A datagram waiting for an IPv4 ID or a
partially sent TCP train can still hold another worker's allocation. Shutdown
joins all owners and releases those references before checking and destroying
the first packet pool.

The lower-level N1 primitives below live inside one trusted service process.
They are not the shared NIC wire ABI and must not be mapped writable by an
untrusted peer. See [UDP](network-udp.md), [TCP](network-tcp.md),
[direct I/O](network-direct.md), [DNS resolver](network-dns.md) and
[configuration](network-configuration.md) for
their production integration contracts.

## Owner turns and fairness

`runtime::WorkSchedule` rotates across source/work-class pairs with one total
cross-owner credit budget, independent of source count. Its persistent cursor
prevents a perpetually busy early lane from starving later sources/classes,
even with a one-item budget. Work classes are UDP delivery, TCP delivery,
transport errors, forwarded frames and outgoing packets. One step executes one
owner-confined callback to completion. Empty lanes do not consume item credits;
an empty pass ends the scan. Exhausting item/time credit forces another turn
without parking for a new notification edge.

Copied commands have the separate `net.worker_batch` allowance. NIC progress,
returned credits, direct-I/O expiry and end-of-turn protocol timers remain outside
the cross-owner allowance. Additional timer checkpoints run after a configurable
number of successful cross-owner callbacks. The elapsed-time ceiling is checked
there, not on each packet; it is a target between callbacks, not hard preemption.
A callback or bounded protocol-table scan may exceed it. The policy does not
claim a hard wall-time bound for every operation in the complete owner turn.

Direct requests have a separate maximum per turn and rotate admitted bindings;
expiry still inspects all retained bindings regardless of request allowance.
An executed request makes the owner rescan, so budgeted requests left queued
cannot require another application wake. NIC posting limits remain independent
of callback budgets. Advisory copied NIC hints also have a bounded drain.

The per-provider controls and optional persistent file are documented in
[runtime tuning](runtime-tuning.md#network-work-budgets-and-persistent-policy).
They do not resize queue backing, change the worker count or bypass authority.
New owner settings publish through the existing configuration checkpoint; packet
callbacks take no global configuration lock. Administrative inspection/publication
still uses the existing whole-owner rendezvous. Replacing that for suitable
control events and adding detailed per-worker queue-age telemetry remain future
expansion work, not guarantees of this extraction.

`make test-network-work-schedule` covers full queues at 1/2/4/8/16 owners,
one-item fairness, timer checkpoints, empty passes and remaining-work rescan.
`test-network-direct` covers bounded round-robin direct request execution.
`test-network-tuning-tool` checks whole-file preflight and partial-failure reporting.
The live NIC fixture runs its first provider with one-item cross-owner/direct
budgets, and its replacement with defaults. Run the full NIC matrix and required/
AUTO/masked service execution after loop/lifetime changes.

## Queues and completion credits

`OwnerQueue<T, Capacity>` is a private SPSC queue with cache-line-separated cursors.
A successful push transfers its move-only payload; failure leaves it with the
caller. Release/acquire publication covers the payload. Unsigned cursor distance
works across wrap because occupancy never exceeds the bounded power-of-two
capacity. Only the producer closes; the consumer observes closure before its final
tail check, so an empty scan racing the final publication cannot miss work.

`OwnerLane<T, Capacity>` pairs request/result queues with producer-owned credits
and an owner-owned active ledger. Admission reserves a terminal-result slot before
publication. Claim and completion may be out of order; exact slot/generation checks
reject duplicate or stale completion. Collecting a result returns lane credit,
independently of how long its packet reference remains retained. Slot identities
never wrap: an exhausted generation permanently retires that slot. Producer close
seals admission; owner finish requires drained input and no claimed requests.

One producer thread owns submit/collect/close/credits, and one worker owns
claim/complete/finish. Multiple producers need distinct lanes or an explicit local
aggregator. Never call these methods recursively from signal handlers. Payload
move operations must be nonthrowing. All threads must quiesce before destruction.

The existing libc ring API remains the cross-process copied-record transport.
It has byte-copy, shared cursor and wait semantics rather than transfer of private
move-only packet references; it cannot substitute for these private owner queues.
Notifications are intentionally separate: a production loop captures SharedEvent
before scanning its lanes/timers and uses the existing arm/recheck/park protocol.
N1 does not introduce another wake mechanism or a permanent polling service.

## Packet publication and reclamation

`PacketPool<Capacity, Bytes>` is one bounded allocator shard. Its pool identity is
unique for the enclosing runtime lifetime. A short native pthread mutex protects
private publication/reference metadata; payload copying occurs after the builder
reference is reserved and after dropping that mutex. No allocating backend or
callback runs under the metadata lock.

| Packet operation | Ownership after the call |
| --- | --- |
| `create` | The caller owns a move-only `Pin` to private immutable bytes. |
| `publish` | The publication holds its own reference. |
| `lookup` | Check the pool, slot and generation and acquire a pin atomically with respect to withdrawal. |
| `withdraw` | Close lookup admission. Existing reader pins remain valid. |

Pins retain storage through queue or timer transfer and close. A public key
cannot copy or release a pin. Borrowed byte pointers are read-only and valid
only for the lifetime of their pin.

The final reference drop, including one on another worker, appends the slot to a
bounded deferred-reclaim list. Only the allocator owner calls `collect` to recycle
slots. This keeps reuse under owner control without synchronous cross-owner calls.
A closed pool cannot allocate or publish; existing pins still work. Shutdown is
close, drain/join all users, release all pins, collect, verify live==0, then destroy.
There is no DMA retirement contract in this pool. The NIC transport separately
retains device backing whenever CPU/device access cannot be proved finished.

Capacity and byte size are template-selected profile bounds, not public ABI limits.
Backing is supplied by the enclosing object's lifetime; there is no per-packet heap
allocation. Empty/full/oversize/reference exhaustion are explicit failures. This
first pool stores one segment per pin; packet-chain protocol integration is later
work. Global process/device quotas remain separate from these local pool credits.

## Timers and bounded turns

`OwnerTimers<T, Capacity>` uses an indexed min heap. Arm/cancel/pop cost O(log N),
with no allocation or linear connection scan. Only its owner accesses it; remote
cancellation arrives as an owner command. Every scheduled payload owns its callback
backing. Pop/cancel returns that payload with the node unlinked, before
any callback runs. A callback can retire its connection without leaving a heap
reference to freed state. Old tickets cannot cancel reused slots.

Deadlines are absolute monotonic values supplied by the caller. Checked addition
rejects overflow. UINT64_MAX is a valid deadline, not an inactive sentinel;
`next` returns a separate empty boolean. Backwards virtual-clock observations do
not dispatch work. Stop seals admission; drain transfers pending payloads without
running callbacks, allowing allocation-free cancellation at capacity exhaustion.

The test harness runs two active owners, each with bounded admission and timer
budgets per turn. Its virtual clock deliberately advances without wall-clock waits;
that loop is a deterministic test driver, not the future service idle policy.

## Validation

| Test target | Coverage |
| --- | --- |
| `make test-network-runtime` | Production headers under ASan/UBSan; queue wrap, pool exhaustion, stale/foreign lookup, out-of-order results, duplicate completion, timer cancel/reuse/overflow and 10,000 virtual-clock/model operations. |
| `make test-network-runtime-tsan` | The same two-owner and forced retained-reader races under host ThreadSanitizer, where supported by the host toolchain. |
| `make test-userspace` | The same fixture in Tunix, requiring its completion marker. Two owners each complete 2,000 transferred packet leases. A delayed reader keeps a withdrawn packet alive; remote final release cannot recycle it until collect. |

- Exhausted-pool/timer shutdown verifies full credit/reference recovery without
  allocating teardown objects. Required/AUTO/masked service profiles retain the
  existing hardware-wait qualification independently of this virtual-clock harness.

These are correctness tests, not NIC throughput, flow scalability or hardware
performance evidence. The NIC tests below qualify hostile shared-ring behavior;
N3 Internet validation is documented in [Internet layer](network-internet.md);
The N4 [UDP socket layer](network-udp.md) uses these primitives for cross-owner
delivery; TCP remains the separate N5 gate.

## NIC transport primitives (N2)

`nic_queue.hpp` supplies a private registration table and one queue ledger.
Registrations retain caller-owned backing by trusted object identity and interval;
aliases of overlapping intervals are refused across queues using that table.
The table itself does not acquire kernel pins or grant DMA access. Enrollment must
retain the actual objects, serialize table access and prevent writable aliases.
Buffer IDs increase within an attachment; request/lease IDs increase per queue.

Each consumed valid request reserves a slot and terminal-result credit. Buffer
ownership persists through CQ consumption. Completion can arrive out of order;
TX commitment defeats cancellation, and cancellation produces exactly one ordinary
terminal CQE. A control acknowledgment cannot return the buffer. Sealing prevents
new submissions and drain waits for collected results. Malformed data closes
admission without releasing live leases. `reclaim_retired` is a trusted-owner
operation requiring observable closure, joined CPU users and proven device drain;
it is not a peer operation or timeout escape hatch. Uncertain retirement retains
both the ledger and its backing. Current table searches are bounded linear scans;
these bounded searches make no measured throughput/scaling claim.

`nic_ring.hpp` reads acquired producer cursors and snapshots each SQE before
validation. It never derives private slot indices from peer IDs. CQ consumption is
sampled after acquiring SQ publication, so an immediate buffer repost cannot be
mistaken for a duplicate lease due to an older CQ sample. Private completion tickets
choose CQ positions; published/consumed distance cannot exceed reserved credits.
A full CQ blocks admission without overwriting results. Counter wrap is separate
from nonwrapping identities. The owner must route all completion/cancellation
through the ring adapter once attached, rather than calling the ledger directly.

Ring construction assumes already-proved mapping geometry, cursor-page ownership,
object distinctness, zero initial reserved bytes and backing lifetime. The adapter
checks the cursor record's reserved words and rejects rewind/overrun. It does not
establish these mapping protections itself. The `ControlDecoder` accepts exact
private seqpacket snapshots with expected incarnation/attachment/queue identity,
monotonic control sequence and exact payload/handle counts. The dispatcher still
checks semantic state, object rights, quotas and mapping admission; every received
handle must be disposed of on rejection, including unexpected ancillary handles.

`test-network-nic-queue` covers registration aliases, invalid records, exact control
framing, cross-attachment identity rejection, CQ pressure/reordering, cancellation,
closed-but-retained buffers and cursor wrap/corruption under ASan/UBSan. Its two
threads transfer 4,096 requests through the ring adapter; the same fixture runs
under `test-userspace`. `test-network-nic-queue-tsan` adds host ThreadSanitizer.
These unit fixtures use same-address-space views. Cross-process enrollment,
capability delegation, live DMA retirement and concurrent NIC qualification use
`test-nic-multi[-uefi]`; see [the protected transport](nic.md#protected-shared-transport).
`test-network-nic-transport` additionally runs the production driver control/owner
loop under ASan/UBSan with injected hardware errors and malformed retirement.

## Socket owner placement

`NETWORK_OWNERS=1|2|4|8|16` chooses the signed network runtime's fixed startup
layout (default two). Endpoint identities encode logical owners using this same
layout across UDP, TCP and direct I/O dispatch. It cannot change within a provider
incarnation. Socket owners and interfaces are independent: one socket owner with
two NICs retains a second I/O-only worker. Live redistribution of established
connections is not implemented.

The private `OwnerMatrix` allocates bounded SPSC lanes for the actual worker
count before publication. Each row has one producer, each column one consumer;
shutdown joins all producers/consumers, drains packet pins and closes pools before
freeing lane storage. No packet-path allocation resizes the topology.

Ordinary NIC and socket-owner workers keep their inherited allowed CPU masks.
The scheduler places and migrates them; queue/connection ownership follows the
worker thread, not the CPU. Startup RDTSCP records are observations only, marked
`scheduler-managed`, and do not promise continued execution on that CPU.
`NETWORK_BENCHMARK=1` alone enables the controlled fixture's round-robin affinity
and actual-placement checks. Services must not reserve one core per worker or
encode CPU identity into socket ownership; dozens of services can share CPUs.

`test-nic-multi NETWORK_OWNERS=16 NIC_TEST_CPUS=16 IOMMU_TEST_VENDOR=amd` runs
functional multithread coverage; the runner rejects missing, duplicate or invalid
worker startup records for the initial and restarted service. Protected modern virtio
adds up to sixteen pairs per NIC; `test-nic-mq` exercises those pairs, with
software steering to logical socket owners. See [network measurements](network-benchmark.md)
for host placement, workload balance and the two-vCPU limits.
[Distributed SYN/accept ownership](network-tcp.md) is implemented. The e1000e
backend retains its single RX/TX group.

`test-network-owner-ids` covers all layouts and concurrent ownership transfer on
every active lane under ASan/UBSan. `test-network-placement-runner` rejects
incomplete functional startup evidence or fixed-placement records in ordinary
fixtures. The scheduler-managed follow-up passed sixteen socket owners on four
vCPUs through the eight BIOS/UEFI, Intel/AMD, single/multiple-engine NIC profiles,
including service replacement. Required MWAITX, AUTO and masked service execution
also passed, including the live thread-affinity/migration tests. These functional
tests do not qualify throughput.

## Runtime wake and timer contract

Each worker owns a private `CompletionNotification`, initialized before starting
any producer. Capture precedes queue inspection. Successful cross-owner enqueue,
command publication, returned output credit and final packet-pin release notify
the destination after publishing state. Packet-pool callbacks run outside the
metadata mutex and their targets outlive every pin. Listener accept/close changes
also wake remote ticket owners. All threads join before notification unmapping.

An idle worker combines its private event, NIC control-FD readiness and the earliest
TCP/SYN-cache, ARP, fragment or direct-offer deadline. Idle established TCP sockets
have no periodic timer. Local delivery created behind a scan requests another turn;
a past-due output retry uses a bounded one-millisecond deadline if backpressured.
NIC hints are drained in bounded batches, and transport kicks occur only after SQ
publication or CQ consumption. No idle kick/response loop is required.

The signed provider captures a kernel-owned advisory broker generation before
requesting direct-binding scans and fetching copied work. Waiting rechecks that
generation and provider incarnation. Direct clients cannot write the private
aggregate: their existing checked binding kick advances the kernel generation.
A generation captured after a kick must still request a scan before parking.
The aggregate currently covers all registered network providers; unrelated changes
can cause a bounded rescan but grant no authority. Generation exhaustion fails
explicitly. Dispatcher command-lane backpressure uses a separate private event.

The shared-event helper performs the existing capability-qualified hardware brief
wait followed by combined kernel parking. Normal execution selects libc AUTO;
explicit backend measurements still require common-TSC/CPL3 qualification and
hardware-attempt counters. Runtime idle counters report actual parks and timed
parks; they alone do not prove WAITPKG/MWAITX execution or performance.

## Protocol sources

The network service adapts selected algorithms from FreeBSD stable/15,
revision `646a485c3b2f08906b3a75da656da3466438e758`. Flow ownership,
capability checks and the transport between driver and service are Tunix interfaces.

- [Upstream io_uring(7)](https://github.com/axboe/liburing/blob/master/man/io_uring.7): SQ/CQ, batching, correlation and completion ordering; design reference, not a Tunix ABI promise.
- [FreeBSD netisr(9)](https://man.freebsd.org/cgi/man.cgi?query=netisr&sektion=9): flow-aware multiprocessor dispatch.
- [FreeBSD in_pcb.h](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/in_pcb.h): PCB lookup, locks and SMR contracts.
- [FreeBSD epoch(9)](https://man.freebsd.org/cgi/man.cgi?query=epoch&sektion=9): reclamation and preemption caveats.
- [TCP input](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/tcp_input.c), [timers](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/tcp_timer.c), [syncache](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/tcp_syncache.c), [NewReno](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/cc/cc_newreno.c) and [IPv4 reassembly](https://github.com/freebsd/freebsd-src/blob/stable/15/sys/netinet/ip_reass.c).
