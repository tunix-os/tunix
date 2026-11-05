# Network owner-runtime foundations

See [Internet layer](network-internet.md) for N3 protocol owners, routing and
protected NIC integration.

N1 supplies internal building blocks under `userspace/services/network/`. It does
not itself start a network service, expose Internet sockets, or process NIC traffic.
N2 adds a separate controlled startup probe, documented in [NIC services](nic.md);
that probe exercises protected transport; N3 adds private protocol owners with
bounded packet storage to the same qualification.
These objects live inside one trusted service process. They are not the shared
NIC wire ABI and must not be mapped writable by an untrusted peer.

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

`create` returns a move-only `Pin` to private immutable bytes. `publish` adds an
independent publication reference. `lookup` checks pool/slot/generation and pins
atomically with withdrawal. `withdraw` prevents new lookup without invalidating
existing readers. Pins keep storage alive through queue/timer transfer and close.
They cannot be copied or released by forging a public key. Borrowed data pointers
are valid only while their pin lives; callers must not cast away constness.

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

- `make test-network-runtime`: production headers under ASan/UBSan; queue wrap,
  pool exhaustion, stale/foreign lookup, out-of-order results, duplicate completion,
  timer cancel/reuse/overflow and 10,000 virtual-clock/model operations.
- `make test-network-runtime-tsan`: the same two-owner and forced retained-reader
  races under host ThreadSanitizer, where supported by the host toolchain.
- `make test-userspace`: the same fixture in Tunix, requiring its completion marker.
  Two owners each complete 2,000 transferred packet leases. A delayed reader keeps
  a withdrawn packet alive; remote final release cannot recycle it until collect.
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
