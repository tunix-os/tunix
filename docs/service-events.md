# Shared events and descriptor waiting

`<tunix/event.h>` provides the native `tunix_wait_events` operation. It waits for
shared 64-bit event words together with ordinary poll descriptors and an
absolute monotonic deadline. The descriptor count follows `RLIMIT_NOFILE`,
as it does for `poll`. The combined wait uses existing futex and
descriptor-lifetime machinery.

## Admission and lifetime

Version 1 has a fixed 56-byte request. Set version=1, bytes=sizeof(request), and
flags/reserved/event_ready=0. `event_address` must name an aligned readable word
in ordinary shared backing. Private memory is rejected. The event's existing
futex key pins the shared object and frame by object-plus-offset, independent of
the virtual address subsequently being unmapped/reused. No caller-chosen PID or
physical address is accepted. Descriptor admission still requires POLL rights.

A blocking wait subscribes to the existing futex FIFO and poll sources before rechecking
their predicates. Wake uses the existing TU_FUTEX_WAKE operation on any alias of
the same shared word; combined waits count against its requested wake count like
ordinary futex waiters. A shared store alone does not wake a kernel-parked waiter.
Generic event publishers should wake all consumers of their event key.

Bucket -> wait queue -> thread -> run queue ordering is preserved. VM population
and key acquisition happen outside these locks. Subscription removal completes
before releasing file/key pins or stack wait storage; allocation, rights, signal
and copyout failures use the same cleanup. No queue lock spans user copying.

The return value counts ready descriptors. `event_ready` separately reports that
the full 64-bit value changed or a futex wake was received. Wakes may be spurious;
queues must always be inspected again. Deadline zero inspects without parking;
UINT64_MAX waits indefinitely. Signal interruption returns EINTR even with
SA_RESTART, like poll. Successful readiness need not consume anything. A failed
copyout likewise consumes no queue payload and authorizes no request replay.

FD pins preserve existing close-during-poll semantics. Closing another duplicate
does not cancel a pinned wait, and surviving writer references postpone HUP.
Control-channel shutdown or controlled binding retirement remains the explicit
peer-lifetime mechanism; EOF is not a universal process-death signal.

Notification authority comes from existing descriptors and scoped capabilities,
never a caller-selected PID or APIC destination. Controlled bindings retain exact
role incarnation semantics; notifications grant no additional authority.

## Multiple independent words

`tunix_wait_events_many` uses a version-2, 56-byte envelope containing an array of
1–8 `{address, expected}` specs. Each address must meet the same readable shared
backing and alignment rules as v1. Admission snapshots the specs and pins each key;
partial failure releases all acquired keys. Version 1 and its layout remain valid.
The descriptor count/rights and absolute deadline keep their existing semantics.

`event_ready` is an eight-bit readiness mask in v2, rather than v1's boolean.
Each bit reports changed state or a possibly spurious wake for that subscription.
The return value still counts ready FDs. The final park condition rechecks every
retained predicate; all subscriptions are removed before any backing or stack
storage is reclaimed. Ordinary poll/select construct no event subscriptions.

V2 and V3 callers can set `TUNIX_EVENT_REPORT_PARK` for one wait. On success
the flags also contain `TUNIX_EVENT_PARKED` if the calling thread switched off
its stack on the poll queue at least once. Reinitialize flags before reusing
the request. Descriptor readiness, predicate masks and deadlines are unchanged.

`tunix_wait_events_vector` extends this to 128 predicates in the version-3
envelope. Its `ready_words` pointer names `ceil(event_count / 64)` writable
64-bit bitmap words. Predicate indices are stable from input through copyout.
The kernel allocates request-sized storage beyond the eight inline slots.
Version 1/2 callers retain their result layouts and ordinary allocation-free
predicate storage. [Linux futex_waitv admission and allocation](https://github.com/torvalds/linux/blob/v6.12/kernel/futex/syscalls.c#L272-L300)

The internal NIC helper additionally offers an opt-in fast rescan when a
predicate already changed. That userspace return does not sample FDs and requires
bounded busy-loop FD checks; the public kernel operations and ordinary helper
callers retain unconditional FD inspection. Idle parking still combines all
predicates and descriptors with no periodic wakeup.

Independent words avoid a cross-provider writable aggregate; see
[NIC directional notifications](nic-notifications.md) for the first user.

A V2 or V3 caller can append a `tunix_event_cost` output to its request and
include it in `bytes` to sample the calling thread's scheduled CPU time.
Setup includes key lookup and descriptor subscription. Retirement measures
unsubscribe, descriptor release and poll-entry disposal. Final VM page
unpins occur outside that interval. The empty clock pair estimates timing
overhead. Ordinary requests keep their original size and take no samples.

If a generation changed during key lookup, the kernel rechecks every retained
word. When a change is still visible it samples descriptor readiness immediately.
Each descriptor still requires POLL rights and reports closure or an invalid
slot normally. A restored generation goes through ordinary subscription and the
final park-boundary check. An immediate deadline uses the same snapshot path.
A single control descriptor fits in the waiting thread's local storage. Larger
sets allocate entries according to the requested count.

## Hardware-assisted userspace helper

`userspace/services/shared_event.hpp` supplies `EventState` and `SharedEvent` for
cooperating participants: one consumer and multiple producers. The caller owns
the shared mapping and keeps it alive until all participants have stopped. This
helper is internal, not a stable shared-memory wire ABI or a hostile-peer broker.
A producer with writable aggregate state can disrupt every participant sharing
it; do not share one cooperative event across unrelated untrusted providers.
Each future cross-trust connection needs its own admitted event/control lifetime.

The consumer captures `observe()` BEFORE scanning all covered queues. If there
is no work, `wait(expected, fds, count, deadline, event_ready)` briefly waits using
the existing qualified event helper, arms kernel notification, and enters the
combined wait. The kernel rechecks the full sequence after subscription. Producers
publish payload first, advance the sequence, then wake if the consumer was armed.
Sequentially consistent arm/sequence operations close the park transition race.
A producer that observed an armed consumer must finish its notification; process loss must also be
observable through control lifetime. Thread cancellation inside publication is
outside this helper's contract. The consumer disarms after the wait returns.

The brief phase uses MWAITX/WAITPKG when qualified, otherwise bounded PAUSE; a
single-CPU guest and explicit PARK skip it. The monitor hint observes the low
word, but timeout bounds the hint and kernel comparison uses all 64 bits. FD
readiness is still sampled when the event has changed. No kernel call per event
is needed while the consumer is unarmed; parked delivery uses existing futex
wake. The helper introduces no periodic idle scans and no new hardware wait
qualification policy. UINTR delivery is not implemented.

Fork retains shared storage but does not authorize a second consumer of one
event. Exec tears down mappings normally. Unlike process-bound direct service
bindings, these explicit ordinary shared mappings are not automatically made
inert on fork. Protocol ownership and explicit handles remain necessary.

## Coverage

The live userspace fixture exercises prechanged/full-width events, poll deadlines,
invalid requests/private backing, attenuated FD rights, retained-writer closure,
read-only result copyout failure, signal interruption, exact vector bits across
the 64-bit boundary, a parked wake at predicate 127, and a forked producer
publishing 256 times through a separately mapped alias. Service-execution runs
require its marker and measure its own hardware attempts in the selected profile.
Ordinary futex and poll regression tests run alongside it. The kernel mapping
implementation separately qualifies retained shared-key backing lifetime; the
fixture does not force a concurrent consumer unmap during admission.

The reference runtime uses `CompletionNotification` for its trusted workers'
completion ledgers. The default owns one shared page and captures the event before
each scan; combined waits cover completion, listener, client control, stop and
setup deadlines. `Config::shared_completion_event=false` selects the existing
coalescing pipe backend explicitly. Both backends have deterministic enrollment
race and real startup-quota failure tests. Shared backing is retained through
worker joins and reclaimed on initialization failures and shutdown. The runtime
records combined-wait and event-wake counts, alongside existing per-dispatcher
hardware-helper counters. See [service execution](service-execution.md).

Client control records still use their separately authorized copied transport.
A private worker event does not authorize a multi-provider writable aggregate
or change the client wire protocol. Dependent request ownership is documented in
[bounded asynchronous dependencies](service-dependencies.md). Broader cross-trust
queue integration remains a [future extension](service-notifications-plan.md).

### Armed-state ownership

For the private `SharedEvent`, only its single consumer arms and disarms the
wake flag. A producer release-publishes its generation, reads the flag and issues
an advisory futex wake when armed. It must not clear the flag: an older producer
can be delayed between generation publication and notification, then consume a
new consumer arm before the new kernel subscription exists. Later publications
would then omit their wake. Duplicate wake syscalls are safe; the kernel retains
subscription readiness. The combined kernel wait also rechecks the pinned full
counter at its final park boundary. The native event tests cover the delayed
notification ordering and sixteen concurrent consumers with a completion aggregate.
