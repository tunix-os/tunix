# Direct terminal transport integration

The physical console and [PTY endpoints](pty.md) use the common libc read/write
dispatcher with a built-in terminal adapter to reach the signed terminal service.
Raw syscalls reach the same service and line discipline through the mediated path. See [job control](job-control.md) for foreground ownership and [checked copies](checked-copy.md) for application-buffer faults.

| Connection page | Writer | What a peer can use it for |
| --- | --- | --- |
| Request | Client | Submit a bounded request. The service derives client identity from the kernel attachment. |
| Response | Service | Read results. The client validates lengths and sequences before use and never treats a service-supplied address as an application pointer. |
| Control | Kernel | Both peers read the live authority and connection identity. The client takes mapping addresses from this page. |

Enrollment is process/image/descriptor bound, with exclusive process ownership
of the address space and FD table. Console and PTY slave enrollment additionally
require the controlling foreground group; a PTY master retains its independent
descriptor authority across slave foreground changes. Ordinary threads remain
eligible. Client request arbitration is try-only;
a contending/reentrant libc caller can use the mediated path. Raw syscalls always
remain supported. Transport publication is release/acquire and all shared lengths
and sequences are bounded/validated before acting. Checked copies report EFAULT;
uncertain published operations are never automatically replayed.

The authority gate serializes enrollment and foreground/group/session changes.
FD-table enrollment gates serialize descriptor replacement/attenuation and sharing
against enrollment; short table locks never span worker calls or VM changes.
Exec/exit withdraw process endpoints; cross-process CLONE_VM/CLONE_FILES withdraw
before publishing another owner. F_SETFL must account for descriptions shared
across independently copied tables. Ordinary transfer of a descriptor grants no
right to reuse the sender's protected mappings.

Withdrawal closes the kernel control word first, asks the owning service worker
to drain/remove the attachment, then replaces client mappings with closed pages
and retires service aliases before reusing live frames. A confirmed detach
permits server VA reuse; without confirmation the server addresses also remain
mapped to inert storage.

Prepare closed backing at
enrollment: reclamation must not depend on allocations after authority closes.
Inherited and retired client addresses remain harmless and unavailable for reuse
until VM teardown. Bound both active connections and retained reservations, with
mediated fallback on exhaustion. Worker loss closes all control words immediately;
uncertain mappings remain retained until all aliases have been retired.

## Read transactions and uncertainty

The service retains a bounded input snapshot while libc copies it to the
caller. Publication alone does not settle whether the caller received it.

| Read outcome | Result and disposition |
| --- | --- |
| Checked copy succeeds | Return the copied bytes, even if the ACK is lost. |
| Copy fails and cancellation is confirmed | Return `EFAULT`. The input remains available. |
| Copy fails and cancellation cannot be confirmed | Return `EIO`. Delivery is uncertain. |
| Exposed reservation expires after five seconds | Consume the snapshot. A late cancellation cannot restore it. |
| Flush or withdrawal | Invalidate old tokens. |

Expiry bounds credit retention by a stalled client or a signal handler that
reenters read while the interrupted caller holds the credit.

Empty/busy reads fall back to the mediated interruptible input wait; a shared
request never waits indefinitely for new keyboard input. Reentrant/contending
calls use try-only arbitration and can take the mediated path. A published
request with uncertain completion poisons its local credit rather than reusing
it or replaying the operation. Subsequent calls can still use the mediated path.

## Bounds and discovery

The common pool allocates one kernel record per live terminal connection, with
three 4-KiB pages of shared backing. The [VM page budget](service-dispatch.md#kernel-lifetime-and-locking)
covers live and inert aliases. Closed mappings survive until VM teardown, so
repeated enrollment and withdrawal can exhaust the budget and select mediated
I/O. Fork funds its own closed reservations. Exec starts with a fresh VM.
Confirmed service detach makes its reservations reusable; uncertain detach
retains inert server reservations. Prepared retirement pages on both sides make
withdrawal allocation-free.

The libc cache is per thread, using dense indexing for the low 1,024 descriptor
numbers and tagged slots for larger descriptors. Failed
enrollment is cached to avoid probing every nonterminal I/O. Normal open/dup,
fork and terminal-control wrappers clear negative probes. Raw descriptor changes
or another thread's updates can leave a negative cache on the mediated path;
correctness does not depend on rediscovering direct eligibility. A positive cached
pointer always checks its kernel control page; raw fork inherits closed pages
and triggers fresh enrollment. No process-global registry page is needed.

Hardware waits reuse the qualified libc policy. After bounded spinning/wait hints,
WAIT arms a kernel-owned waiter word and kicks the service. Publication precedes
the service's waiter check, preventing lost wakeups. The physical VT owner
arms wake-capable producers, rescans their rings, then parks until a publication or the next cursor, lease or retry deadline. Legacy
producers still require a one-millisecond timed wait. Physical console output reaches
the kernel display/serial sink; PTY output remains a byte stream to its master.
Direct transport removes client data copying through
the kernel, not hardware mediation. No throughput claim is made here.

## Qualification

`make test-userspace` requires the direct-terminal marker: actual libc shared
writes, unpublished faulting/partial copies, raw syscall fallback, raw fork with
an occupied parent credit, failed enrollment result-copy cleanup, immutable live control/response pages,
rights/foreground/description
withdrawal, CLONE_VM/CLONE_FILES exclusion, malformed lengths, same-process threads
racing close/replacement, reservation exhaustion and service death with a live
mapping. Boot VM tests exercise prepared close with allocation budgets at zero.

`make test-keyboard` and `test-keyboard-uefi BASH=0` inject real PS/2 input, prove
actual direct read/cancellation counters in self-test builds, preserve input on
EFAULT, distinguish EOF from VMIN=0, and exercise a signal handler's nested read
while an exposed reservation expires. They reject a stale cancellation and check
no replay of the earlier line. Production runs use the same protocol with counters
disabled. The broader matrix is recorded under `build/terminal-direct-results.json`.

## Common libc dispatch extraction

`userspace/libc/service_dispatch.hpp` owns the bounded per-thread enrollment cache
and routes explicit not-submitted, rejected-without-effects, completed and unknown
results. `terminal_direct.cpp` supplies terminal operation IDs/types and counters to
`service_stream_adapter.hpp`, which shares checked-copy and read/write/ACK mechanics
with the independent stream adapter. Native syscall entry points bypass dispatch for
bootstrap/transport use; the interpreter never needs the application cache/TLS.
The built-in registry is constant-initialized and admits no provider callbacks.

Kernel enrollment/lifetime now uses the common binding pools. Terminal foreground
and session policy remains separate. See [service dispatch](service-dispatch.md)
and the [authority audit](service-authority-audit.md).

[PTY master/slave dispatch](pty.md) uses the same mapping and read-credit protocol,
with endpoint-specific authority and conditional shared-status notifications.
