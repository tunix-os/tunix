# Direct Unix stream I/O {#unix_direct}

Local `SOCK_STREAM` endpoints can exchange bytes through shared pages.
Anonymous pairs offer this automatically. A pathname listener can opt in. File descriptors, pathname lookup, access checks,
credentials and descriptor passing keep their [usual semantics](ipc.md#pathname-unix-sockets).
The [desktop buses](desktop-bus.md) use this path.

## Anonymous pairs and process launch

Use `socketpair(AF_UNIX, SOCK_STREAM, 0, fds)`. A launcher can fork, close
opposite ends and exec a worker. The first eligible use of each end binds
the current process and image. An idle pair allocates no shared pages.
The same rules apply to transferable `TU_SOCK_DATA_ONLY` pairs, which can
never carry ancillary FDs.

| Stage | Contract |
| --- | --- |
| Before enrollment | Either end can select kernel queues by setting `SO_TUNIX_DIRECT_IO` to zero. Changing the offer once setup begins returns `EBUSY`. |
| First use | One descriptor slot, including outstanding transfers, must own this end. A temporary duplicate leaves libc free to retry. Kernel I/O and polling pins do not count as slots. |
| One end enrolled | Both directions use the kernel. If this owner leaves before activation, its mappings become inert and staging pages are discarded. A fresh owner may enroll. |
| Both enrolled | Each direction waits for any older kernel prefix to drain. Existing poll and epoll watches and blocked readers follow the transition. |
| After activation | A new alias uses mediated I/O. Withdrawal of an owner ends direct access for the connection. Both sides can drain previously accepted data. |

## Opt in at a pathname listener

```c
#include <sys/socket.h>

/* fd is a bound SOCK_STREAM socket. The optimization is optional. */
int enable = 1;
int offered = setsockopt(fd, SOL_SOCKET, SO_TUNIX_DIRECT_IO,
                         &enable, sizeof enable) == 0;
if (listen(fd, SOMAXCONN) == -1)
    return -1;
```

An offer applies to future connections. A client just calls `connect`. Both
applications keep using libc. On first use, libc requests a binding for the
actual descriptor through `TU_INTERFACE_FD`. The kernel selects the
`TU_INTERFACE_UNIX` adapter for local sockets. Both endpoints must enroll
before the kernel opens the two directions. Each direction waits for any
older queued bytes to drain.

Use `getsockopt(fd, SOL_SOCKET, SO_TUNIX_STREAM_INFO, ...)` on either connected
endpoint with a `struct tunix_unix_stream_info`. `eligible` reports the offer,
`active` reports whether both mappings are live and the window sizes are in
bytes. Call, byte and wake counters come from the local writable page. Use
them for diagnostics only. A connection that retired a binding can retain
its counters even when `eligible` is now zero.

## Queue and wait contract

| Resource | Writer | Reader | Rule |
| --- | --- | --- | --- |
| Transmit extents | Sender | Receiver | Copy to the ring before publishing. The receiver copies into private application memory before releasing space. |
| Endpoint progress | Local process | Peer and kernel | Publish the local transmit tail and receive head. Bound all distances by the admitted window. |
| View | Kernel | One endpoint | Local addresses, capacities, binding identity and rights stay private to that endpoint. |
| Wait state | Kernel | Both endpoints | Directional interest, effective buffer limits, nonblocking state and sealed directions. |

Direct transfers remove the kernel payload queue on this path. There are still
two user copies per hop. The sender may reuse its input immediately after a
successful call. A peer with a writable alias can alter a shared byte even
after publication. Parse and validate the private copy. Transfer a separately
authorized object if the application needs a different ownership protocol.

| Operation | Fast path | When the kernel participates |
| --- | --- | --- |
| `read`, `write`, vector and socket calls | Checked copies, including partial progress, peek and empty nonblocking reads | Growth, conflicting claims, control records, unsupported flags or vectors larger than libc's stack scratch area |
| Single-FD `poll` or indefinite, unmasked `ppoll` | Cached, authorized ready result or immediate `poll` timeout | A blocking input-only wait can use the binding. Timed sleeps, masks, errors, shutdown, multiple FDs and mediated suffixes use ordinary polling. |
| Empty blocking read | Bounded hardware waits, then a fresh shared receive after waking | Register interest, recheck readiness and park without copying the payload. |
| Full write | Retry growth at an empty boundary | Queue a suffix or park until the peer makes space. |
| [Persistent event sets](ipc.md#persistent-event-sets) | Queued level readiness suppresses redundant kicks | Rearm interest before rechecking readiness. Edge watchers remain armed and one-shot watchers need explicit rearming. |

A cursor claim never spins on another application thread. A signal handler
can use the mediated path even when it interrupted a copy. Publication precedes
checking for a sleeper. A waiter announces interest before its final check.
A missed or failed kick after publication never causes a second send.

### Sleeping without transferring the payload

Only an empty blocking read spends the full libc handoff budget. Each qualified
MWAITX or WAITPKG attempt requests at most 500 ns. The calling thread can
still be preempted.

| Observation | Action |
| --- | --- |
| No data yet | Try up to twelve waits. A peer claiming the cursor for either a request or a reply can extend this by up to twelve more. |
| Repeated misses | Skip the next 1, 3, 7, 15 and eventually 31 idle probes. A peer claim allows an earlier probe. Successful handoff resets the backoff. |
| Blocking input poll | Try once for an active writer. Nonblocking operations never wait. |
| Budget exhausted or hardware unavailable | Drop the local claim, then call `TU_BINDING_WAIT` with the binding identity. No application lock or claim spans the sleep. |
| Wake | Revalidate the mapping and take a fresh claim. A competing reader, shutdown or ancillary boundary can require a mediated receive. Closing the binding while asleep cannot redirect the waiter to a reused descriptor. |

The kernel holds a file reference across the wait. It never retains a
pointer into a retired binding. A read wait can be interrupted, restarted
with `SA_RESTART`, or cancelled by pthreads. It never commits bytes.
Normal notifications use a register argument for the binding identity.
The original [binding record](service-dispatch.md) remains supported.

For indefinite `POLLIN`, `TU_BINDING_POLL_READ` checks the binding's
poll right and waits even on an `O_NONBLOCK` socket. Poll interruption
returns `EINTR` regardless of `SA_RESTART`. The result reserves no data.
Libc checks the original mapping and cursors again before reporting readiness.
Repeated exchanges may use a short [scheduler handoff](scheduler-interactive.md#ipc-handoffs).

See [application qualification](platform-qualification.md) for measured
handoff costs under load.

The kernel derives the peer from the binding and checks its own read,
write and poll subscriptions on each kick. Lifecycle transitions still
wake both sides. Readers take the queue head without registering a signal
wait unless there is actual contention. Pipe resizing uses the same
admission rule.

## Ordering and credentials

| Transition | Effect on the byte stream |
| --- | --- |
| Raw syscall, proxy descriptor or `SCM_RIGHTS` send | The kernel freezes publication and records a private boundary. Read the shared prefix before the mediated suffix. Delivery and [cycle checks for nested pairs](ipc.md#descriptor-receive-outcomes) stay in the kernel. |
| Raw receive or concurrent reader | A reservation freezes consumption. A losing direct claim cannot commit the same bytes twice. A peek or failed copy leaves the head unchanged. |
| Receiver enables `SO_PASSCRED` | Preserve the old unstamped prefix. Subsequent writes use kernel-stamped credentials, including a change of writer on an inherited FD. Only this direction needs mediation. |
| Mediated tail drains | Resume direct writes if still open and per-send credentials are off. |
| Shutdown, rights withdrawal or close | Stop new claims and preserve accepted bytes for ordinary draining where socket semantics allow it. |

`SO_PEERCRED` describes connection establishment. `SCM_CREDENTIALS` describes
the actual sender. An application cannot attach its own identity by writing
a shared header.

## Memory and lifetime

Each direction starts with one page. When demand exceeds the current window,
the sender requests geometric growth up to the logical socket buffer. The
kernel maps both aliases before changing the wrap mask at an empty boundary.
Failure leaves the previous window usable. A stream can carry messages much
larger than one window.

Larger windows stay warm until a wired-page reservation fails. The kernel
then tries to shrink idle windows charged to the same UID. It rotates
candidates, checks at most one per requested page and skips busy connections.
Both cursors must be idle and the stream empty. A kernel copy holds a separate
pin for the duration of the copy.

After the base page becomes the active window again, the kernel retires
the extra mappings on both sides and waits for TLB acknowledgments before
returning frames to the allocator. The next burst can grow fresh extents.
A failed enrollment leaves the ordinary socket usable.

| Charge | Resource |
| --- | --- |
| Local socket pool | Endpoint metadata, frame vectors, binding objects and mediated queue storage |
| [Wired IPC budgets](ipc.md#shared-backing-futex-identity-and-synchronization) | Physical pages charged once to the connecting real UID and the system |
| [Service mapping budgets](service-dispatch.md) | Live aliases, per-address-space inert backing and retained mapping history |

Enrollment verifies the selected process incarnation, exec image, FD rights,
address space and descriptor table. Normal pthreads can share a binding.

| Descriptor or process change | Direct access |
| --- | --- |
| `dup` or descriptor received through `SCM_RIGHTS` | One FD per endpoint may enroll. A pathname connection also requires the original connecting or accepting image. Other descriptors use mediated I/O. |
| Private fork, including a raw syscall | The parent's binding stays live. The child has inert mappings and uses the inherited FD through the kernel. |
| A different process shares the VM or descriptor table | Both endpoints fall back to the kernel before the new owner runs. |
| Owner execs, closes the enrolled FD or narrows its rights | An active connection cannot enroll again. An inherited FD can still drain bytes and perform permitted I/O. A new connection can negotiate fresh mappings. |

On withdrawal the kernel closes publication, removes the binding from both
indexes and invalidates all of its aliases in one TLB synchronization.
Retired addresses stay inert. Read-only aliases point to zeroes and writable
ones to a private discard page. Adjacent reservations coalesce, with retained
region and page-table costs still charged. RSS counts each mapped sink frame
once. No stale pointer can designate a replacement connection.
