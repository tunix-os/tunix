# Service-backed libc I/O

Ordinary libc `read`/`write` select trusted local adapters for kernel-enrolled service
bindings. Explicitly registered loadable adapters precede built-ins; there is no
automatic provider-supplied library loading. Terminal I/O, [Internet sockets](network-direct.md), [Unix streams](unix-direct.md)
and the independent echo-stream fixture use this path.
Native syscalls keep the same descriptor operations, including blocking and
nonblocking behavior, access modes, per-FD rights and kernel poll aggregation.
There is no service-injected code, new vDSO or implicit dynamic-library loading.
See [the authority audit](service-authority-audit.md) for the boundaries checked
and [terminal transport](terminal-direct.md) for foreground/read-lease policy.

## Selection and acceptance

Libc makes one `TU_BINDING_ENROLL` request with `TU_INTERFACE_FD` on
first use. The kernel classifies the file, then the chosen backend checks
the current descriptor again under its enrollment gate. A successful reply
names the actual interface and its kernel-published control address.
Applications targeting a specific interface can still request it explicitly.

| Lookup in `userspace/libc/service_dispatch.hpp` | Behavior |
| --- | --- |
| First read or write | Make one probe even if the FD belongs to a regular file. |
| Positive hit | Check the live word before dispatch. The control address and local adapter index occupy one atomic word. |
| Negative hit | Use the native FD operation. Libc descriptor and control wrappers reset the hint. |
| Signal during enrollment | Try once. An occupied slot falls back without waiting. |
| Large FD | Check the descriptor tag. A collision can cost another lookup of an existing kernel binding. |
| Single-socket poll | Inspect the cache without creating a binding or negative hint. |

Scalar, vectored and message I/O share this per-thread cache. The tag is
private to libc. Only compiled-in adapters interpret control pages. Neither
a peer nor a numeric interface ID can supply callbacks or grant authority.

Raw changes can leave a thread using mediated I/O longer, without
changing correctness. Positive entries check their control word every time.
Fork inherits permanently closed pages at the same virtual addresses, including
when the caller bypasses libc's fork wrapper. Exec starts a fresh cache and VM.
Ordinary threads can enroll; cross-process shared VM or FD tables stay mediated.

| Adapter result | May libc retry through the native FD? | Caller-visible behavior |
| --- | --- | --- |
| Not submitted | Yes | The provider has accepted no work. |
| Rejected without effects | Yes | The rejection establishes that native fallback cannot duplicate effects. |
| Completed | No | Return the result. A completed read returns bytes already copied even if its ACK is lost. |
| Unknown after publication | No | An uncertain write returns `EIO`. A read copy fault promises preserved input only after confirmed cancellation. |

Once dispatch selects an adapter it never tries another adapter for that
operation. Try-only arbitration lets a signal handler reenter without waiting
on a userspace lock held by the interrupted caller.

The terminal and echo stream share sequence, wait and ACK logic in
`service_stream_adapter.hpp`. Internet sockets use their own batch protocol
and the same wait helpers. Local streams use two independent byte cursors.
Each adapter retains its operation IDs, page types and instrumentation.
`ServiceClient` retains its single-owner contract and excludes signal reentry.
Bootstrap I/O in the interpreter bypasses dispatch entirely.

## Kernel lifetime and locking

`TU_SERVICE_BINDING` is an operation of the existing service-control syscall.
Its version-1 request has an exact size and zero flags/reserved fields. ENROLL
uses a real descriptor; WAIT/KICK use the enrolled interface/identity pair and
must come from the owning process. Pool identities never recycle. The retained
binding fixes the provider incarnation; restart cannot retarget an old object.
Legacy terminal enrollment is a wrapper over this same pool.

Enrollment takes the image gate, then Files enrollment exclusion. It pins and
classifies the immutable file operations **before** taking the backend policy
gate. Otherwise a service's diagnostic or IPC calls could block on its own
attachment RPC. The common pool owns mapping/description/Files/Space pins and
completion parking. Terminal policy retains its existing authority mutex and
foreground/session checks. The stream fixture and network sockets each have an independent policy mutex.
Short index/table locks never span user copies, VM changes or service calls.

Close, replacement and attenuation use the common FilesChange hook. It checks for
actual matching bindings before acquiring a provider gate; a binding in another
backend does not justify taking that gate. F_SETFL takes the description's own
policy gate through flag publication, including descriptions shared by independent
FD tables. Terminal and stream bindings withdraw first. Direct socket offers
already execute nonblocking, and the copied path checks current flags before a
wait. The socket backend therefore updates its enrolled read-only flag mirrors
under the gate. Cost scales with the memberships of the changed description. Process transitions use the common registry and skip policies without a live
binding for that process. Image exclusion or the published dying flag prevents
new admission during this check. Terminal foreground transitions remain specific
to terminal policy.

The common kernel pool allocates records per live binding and indexes them by
process, descriptor table and provider. Individual providers retain their own
admission policies. Network uses the
[grouped socket policy](network-direct.md#lifetime-and-authority). Direct Unix
streams have [per-connection windows](unix-direct.md#memory-and-lifetime) and
retain compact, charged mappings to per-space sink pages after withdrawal.
The remaining lifetime rules describe the service/provider adapters. An ungrouped
binding uses three live 4-KiB pages, plus
prepared inert backing for both peers.

Withdrawal closes the control word, asks
the service to detach, invalidates aliases, then releases the live physical pages.
Confirmed detach permits server VA reuse. Without confirmation, server VAs also
remain permanently mapped to inert pages: delayed accesses cannot hit a new
binding. Client VAs always remain inert once exposed, even after a partial failed
copyout. Retirement requires no allocation.

Direct bindings, the USB input link and PTY provider status slabs share a VM
budget. Each page of an alias charges one page for its inert backing obligation.
A confirmed revoke returns that charge after teardown. Inert aliases stay charged
until address-space destruction. Fork funds the child's independent inert pages
against the system budget and can fail with ENOMEM when there is insufficient
headroom. Lowering the per-space budget gates new enrollment in both parent and
child. Exec constructs a fresh address space.

`vm.service_mapping_system_limit` and `vm.service_mapping_space_limit` are page
budgets, with zero selecting 1/16 and 1/64 of managed RAM respectively.
`vm.service_mapping_pages_used` reports the total obligation, including pages
reserved before mapping or preparation. Quota or allocation failure in new
enrollment preserves mediated I/O. These controls account for Tunix's inert
aliases, using page-based admission as Linux does for pinned I/O memory.
[Linux io_uring resource accounting](https://github.com/torvalds/linux/blob/v6.12/io_uring/rsrc.c#L41-L81)

## Independent stream fixture

`make test-service-stream` and `make test-service-stream-uefi` start the signed
role-7 `stream-srv` through the existing Supervisor/controlled-provider path.
`STREAM_TEST=1` is opt-in; normal shell and demo startup never launch it. Its image
is included in the embedded and generated ext2 program sets. Ordinary execution
of that image cannot acquire the role. The profile grants no device, mount,
protected-name publication or child-launch rights. Two retained instances permit
retirement/restart overlap; the broker admits only one connected provider.

`tunix_stream_open(connection_directory, flags)` checks LOOKUP rights and the
exact active provider behind the existing scoped connection directory, then
creates a real anonymous description. It represents the provider's single byte
stream, not a terminal or socket. The description holds only an immutable broker
incarnation, making it a transferable leaf with no outgoing file-reference cycle.
SCM_RIGHTS preserves attenuation; existing descriptors work in capability mode,
and an explicitly delegated directory can create another stream descriptor there.
There is no pathname or global-name authority to recover.

A single userspace worker owns a 4096-byte FIFO and a bounded read lease. Shared
and copied requests use the same buffer implementation. Each request transfers
at most 256 bytes; larger calls may return short counts. Read ACK can preserve
bytes after failed copy; abandonment/expiry consumes an exposed lease to prevent
redelivery. The copied broker has 16 request slots with rotating fetch order and
bounded five-second RPC deadlines.

The mediated reader has a dedicated operation
lease; it holds no VFS table/position lock across RPC. Direct clients use distinct
binding identities. Full/empty buffers return EAGAIN in nonblocking mode, or use
interruptible kernel readiness waits in blocking mode. Control RPC itself can
still wait for the worker; O_NONBLOCK is not a hard latency guarantee.

The worker publishes response bytes before sequence completion, then updates
kernel readiness and wakes parked callers. Poll state follows direct consumption
as well as copied I/O. Provider loss closes direct admission and reports ERR/HUP;
old native operations fail with EIO. The supervisor must explicitly restart and
clients must explicitly reopen. A provider instance cannot bind again after its
broker disconnects; a fresh controlled instance is required.

This fixture is a functional qualification backend, not a networking API or a
production queue performance design. Its worker polls shared pages around a
one-millisecond timed broker fetch. Client warm dispatch allocates nothing and
does not repeat enrollment; a completion wait may cross the kernel, and the
worker publishes kernel readiness after progress. No zero-syscall or throughput
claim follows from using shared pages. Existing qualified hardware wait helpers
are reused; comparative speed claims still require pinned benchmarks.

## Qualification

The host dispatcher tests exercise negative caches, signal-like enrollment
reentry, multiple adapters, closed bindings, malformed results and unknown-result
no-replay. The production FIFO tests cover bounds, wraparound, lease ownership,
cancellation, stale ACKs, expiry and detach under ASan/UBSan.

The live stream tests cover direct and raw I/O, copy faults, readiness, full-buffer
EAGAIN, same-process reader/writer progress, fork, dynamic exec, confinement,
SCM_RIGHTS attenuation, malformed peer operations, descriptor flags, reservation
exhaustion with mediated fallback, and crash after request publication. A
fixture-only detach refusal deliberately retains old server pointers; subsequent
enrollment checks inert storage and different VAs, then writes through the old
response pointer. Its diagnostic output and fork/helper retirement during attach also exercise
the unrelated-policy lock-order regressions. These injected behaviors are absent
when STREAM_TEST=0.

Terminal regression tests additionally cover raw CLONE_VM/CLONE_FILES, concurrent
close/replacement, failed enrollment copyout, foreground transitions, reentrant
signal reads and cancellation expiry. The boot binding matrix uses the production
pool and VM code to sweep frame/metadata allocation failures, reject each peer
publication step, and check exact reference/page accounting after rollback.
Prepared retirement runs with allocation budgets at zero, including unconfirmed
detach with retained inert server mappings. Full validation also includes required MWAITX,
AUTO and masked service execution, USB shell, UEFI pixels and ext2-root persistence.
These are functional emulator results, not physical-machine or performance claims.


## Explicit loadable adapters

`<tunix/service_adapter.h>` exposes version 1 registration/unregistration. A caller
loads its own native DSO with `dlopen`, obtains a callback descriptor and registers
it with that live handle. Registration copies the descriptor and validates every
callback address in an executable segment of the ready module/dependency closure
under the loader lock. An independent handle pins that closure through all calls
and cleanup. Closing the application's handle cannot override this pin. Static
applications keep built-ins; authenticated service roles retain loader refusal.

### Dispatch and callback results

Libc combines the slot generation, admission state and active count in one atomic word. Nonrecycled generations prevent entry through a stale slot. With no registrations, dispatch needs only an atomic empty check. The callback path takes neither the loader nor the registry lock.

After admitting a candidate, libc checks process identity with one native query. This prevents raw fork and cross-process `CLONE_VM` from invoking copied callbacks. The identity syscall applies only to optional loaded adapters.

| Result from a read/write callback | libc action |
| --- | --- |
| `NOT_SUBMITTED` | Let another adapter probe. |
| `REJECTED` | The selected backend proved no effects. Go directly to native fallback. |
| `COMPLETED` or `UNKNOWN` | Return the outcome without replay. |
| Invalid size, reserved fields or state | Report `EIO` with unknown outcome. |

Callbacks run as trusted application code. They must validate descriptor authority through enrollment, use recoverable copies for user buffers, be async-signal-safe and return normally. TLS suppresses recursive loaded callbacks, including signal reentry, and selects built-ins/native I/O. A nonlocal exit can leave an admission count live.

### Unregistering and releasing bindings

Unregister closes admission atomically. Active calls yield EBUSY immediately;
retry after they return. The retire callback then runs outside both locks and
must retire all owned bindings/asynchronous work. Any nonzero error retains the
code pin and closed admission for retry. Only successful cleanup removes the
callbacks and drops the final pin, outside the registry lock; ordinary loader
reclamation then runs finalizers and unmaps unreachable code. Unregistration
itself is not async-signal-safe. Registration/retirement require a registered libc
thread, and recursive registration/retirement is rejected.
The application still owns quiescence for arbitrary dlsym calls.

`TU_BINDING_RELEASE` extends the existing native binding control operation. Supply
version/bytes/interface, exact identity, descriptor=-1 and zero other fields.
Only that process's matching binding can retire; stale/foreign IDs return ENOENT.
The image/enrollment/backend gates preserve fork, exec and FD mutation ordering.
Retirement uses prepaid inert mappings and coordinated detach, including uncertain
peer cleanup. It never closes the application FD. A subsequent operation can
enroll a fresh binding. Local mapping retirement is not proof that an already
published operation had no effects.

Registration slots grow in stable banks. Dispatch skips empty banks using their
live bitmaps, and unregistration finds the precise token in an identity index.
Slots can be reused after callback retirement. Bank addresses stay valid for
the process lifetime.

Libc fork disables every inherited registration and retains its code pin until
exec/exit: copied counts can belong to vanished threads or inherited callback
frames. Inherited slots cannot be unregistered or reused in the child. Fresh child
registrations reuse eligible slots or allocate another bank under fresh identities.

Adapters must initialize/repair their own forked private state before registering
it again. Raw fork and CLONE_VM peers decline loaded dispatch before touching
DSO callbacks. Raw fork does not rekey the existing loader, so fresh loading or
registration requires libc fork or exec; this preserves the loader's preexisting
raw-fork limitation. CLONE_VM peers cannot unregister the parent's registrations.

The DSO stream fixture exercises the production checked-copy/ACK protocol, normal
and raw fork, fresh child registration, shared-VM refusal, signal reentry, malformed
completion refusal, in-flight unregister/fork, retryable cleanup, descriptor reuse,
and executable unmapping after the final pin. Run `test-userspace`,
`test-service-stream` and `test-service-stream-uefi` sequentially.
