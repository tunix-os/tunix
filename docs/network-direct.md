# Direct socket I/O

An application calls the usual socket or file I/O functions. For an eligible socket,
libc exchanges data with the socket’s logical owner in `network-srv` through
protected shared pages. The kernel still creates the socket, checks FD rights,
controls mappings, handles blocking fallback and supplies poll readiness.
The adapter is built into libc. Enrolling a socket loads no provider code.

The [network context](network-udp.md) selects the provider incarnation.
[Service dispatch](service-dispatch.md) supplies the common enrollment and
revocation rules. The [wire layout](../include/tunix/network_direct.hpp) defines
the records shared by libc and the socket owner.

## Data path

`TU_INTERFACE_NETWORK` enrolls an existing socket description. A **membership**
identifies that socket in a group of mappings (a *cohort*) shared by one process
and one provider incarnation. Sockets in the cohort with the same logical owner
share a **lane**. That owner continues processing the socket even if its packets
travel through a different NIC.

| Mapping | Writer | Contents and lifetime |
| --- | --- | --- |
| Cohort controls | Kernel | 32 KiB holds 512 append-only socket records. Both peers read the admitted identity, kind, rights, flags and mapping addresses. A closed record never names another socket. |
| Request page | Client | One outstanding publication per lane. The provider snapshots peer bytes before validating the operation, flags, lengths and chunk count. |
| Response page | Provider | Echoes the membership identity and lane sequence. Libc snapshots and checks the result before using its bytes. |

The kernel provisions a request/response page pair when the cohort first uses
an owner lane. At the 513th enrollment, a fresh cohort can admit the new socket
while the full one serves its existing members. Protected VM budgets govern
growth. Only kernel attachment commands associate a lane with endpoint, cookie,
incarnation and mapping addresses. A request can select only an admitted member
of its own lane. Copied broker and direct request IDs use disjoint ranges.

### Which transfer does libc use?

The adapter handles `read`/`write`, vector I/O and the send/receive family,
including message and address forms. Each owner processes at most one batch per
binding per turn so NIC work, timers and copied commands also make progress.

| Operation | Transfer and result |
| --- | --- |
| UDP send or receive | Inline capacity is 3,584 bytes. A send accepts one whole datagram. A larger send **or a larger caller receive buffer** uses the copied broker before submission. The page size therefore adds no receive truncation. UDP `MSG_TRUNC` can report the original length. |
| Inline TCP send | Publish up to four ordered 896-byte chunks together. The owner submits the contiguous bytes as one send, so `TCP_NODELAY` need not flush each chunk separately. A short count covers the accepted prefix, including across a chunk boundary. |
| Larger connected TCP write | On demand, the kernel checks write authority and maps a staging window writable by the client and read-only by the provider. Libc copies a prefix into it. The owner checks the mapped extent and copies accepted bytes into its retransmission buffer. Reuse the window only after completion. |
| TCP read | Use an ordinary receive offer or an eligible [TCP receive window](#tcp-receive-windows). Both support short stream reads and peek. |
| Unsupported direct form | Libc passes unsupported flags, ancillary data and vectors longer than the adapter’s 16 entries to the native path before publication. Ordinary socket semantics still apply, including TCP `SIGPIPE` and `MSG_NOSIGNAL`. |

## Acceptance and copies

**Fallback requires a known outcome.** Libc tries to claim the lane without
waiting on a userspace lock. A competing caller or a signal handler can use the
native path before publishing anything. Once a request is visible to the owner,
the response determines whether fallback is safe.

| Observation | What libc can do |
| --- | --- |
| Lane busy before publication, or binding unavailable | Use native socket I/O. |
| Owner returns `EAGAIN` with proof of no effects | Use the native path to apply current blocking, timeout and signal rules. |
| Published request has an unknown outcome | Report `EIO` and retain the uncertain lane credit. Other members can use native I/O before publishing. Releasing one member cannot clear the credit or authorize replay. |
| Receive payload and metadata already copied successfully, but commit reply lost | Return the completed read result once. Retrying the read could deliver the same bytes again. |

### Ordinary receive offers

1. The owner reserves one datagram or stream prefix. Libc checks the response bounds and uses recoverable copies for the caller’s payload, source address and message header.
2. On successful copyout, libc commits the token. A consuming read advances the socket. `MSG_PEEK` leaves the data queued.
3. On a copy fault, libc cancels the token. Confirmed cancellation preserves the queued data and returns `EFAULT`. If cancellation cannot be confirmed, return `EIO`.
4. The lease expires five seconds after creation, measured with a fresh clock sample. Expiry or detach consumes an exposed non-peek offer because the caller may already have seen the bytes. Expiry disables direct admission on that binding until retirement and fresh enrollment.

During an offer, sends in the opposite direction can proceed. Competing reads
receive no-effect `EAGAIN`. A copied control operation waits for the exact lease
sequence to advance after a no-effect rejection. Direct commit/cancel can
release this wait without taking the mediated operation mutex. The caller sees
neither the internal `EBUSY` nor a forced cancellation of the reader.

## TCP receive windows

A bulk stream read can fund two additional mappings on its binding. The kernel
publishes both addresses in the read-only control record. Small reads can reuse
an existing window. If allocation fails, ordinary receive offers remain available.

| Phase | Socket owner | Libc reader |
| --- | --- | --- |
| Publish | Expose an immutable contiguous prefix in the client’s read-only payload mapping. Append only into untouched suffix storage. Retain one byte for ordinary delivery so a local read cannot consume the last byte behind a published poll event. | Inspect the published range. Only the separate cursor is writable by both peers. |
| Read | Keep the exposed prefix stable. | Claim the absolute cursor, perform checked scatter and header copyout, then commit consumption by compare-and-exchange. Peek and failed copyout leave the position unchanged. Hint the owner to refill when the batch is exhausted. |
| Withdraw | Exclude new claims and collect the committed prefix before a competing read, shutdown or release. A stalled claim has five seconds **from withdrawal** before expiry disables that publication. | A stale claim cannot commit. The client can acknowledge only bytes within its socket’s published prefix. |

One reader at a time can hold a window for a socket. Both IP families use the
same protocol. Receive and transmit windows charge the protected-mapping budget
and follow ordinary binding retirement and inert fork inheritance.

## Wakes and file status

| Waiter | Publication and recheck order |
| --- | --- |
| Provider dispatcher | Capture the broker event generation, then collect pending owner kicks and check copied work. A racing kick advances the generation and forces a rescan. An idle direct kick needs no message allocation. |
| Client awaiting direct completion | Arm the kernel waiter count, then recheck the response sequence before parking. The owner publishes the response sequence before checking the count. Only a batch with a waiting client needs the completion-wake syscall. |
| Copied caller or poll subscriber | Copied completion wakes the request slot. For readiness, the kernel snapshots the four v1 state fields, publishes the newer sequence under the broker lock and wakes the endpoint’s waiters. Owner publications coalesce per batch. A new sequence can wake a lease waiter even if the readiness bits stayed the same. |

Provider loss wakes all affected classes. `F_SETFL` mirrors status into every
live membership for the open description under the binding gate. Changing
`O_NONBLOCK` through a duplicate keeps enrollment and its mappings. A later
copied retry consults the current flags before blocking.

## Lifetime and authority

| Event | Effect on direct I/O |
| --- | --- |
| FD close, replacement or rights reduction | Close that socket’s record and coordinate its individual detach. Other members retain their rights. See [descriptor probes](#descriptor-probes) for operations that preserve the record. |
| Last member retires | Retire the group mappings using prepaid inert backing. Confirmed detach permits reclaiming server addresses. Uncertain detach closes the cohort to new members and retains inert server mappings. Later cohorts use fresh addresses and lanes. |
| Fork | The child inherits permanently closed mappings at the same addresses. It can use its inherited socket through fresh enrollment. A cached pointer carries no authority. |
| Cross-process `CLONE_VM` or `CLONE_FILES` | Close existing admission and use mediated I/O until ownership becomes exclusive again. |
| Exec or final process retirement | Revoke bindings through the common registry. Warm direct I/O and retirement require no allocation. Lifecycle RPC uses a prepaid envelope and calling-task request records. |
| Provider exit or replacement | Close only that incarnation’s controls. Old descriptions never retarget. Orderly shutdown joins workers and unbinds the provider before freeing owner ledgers. Unbind closes future enrollment, and the provider record stays claimed until role retirement. |

### Descriptor probes

A successful `dup2(fd, fd)` checks the FD under the file-table lock and preserves
membership, flags and mapping addresses. This matters to programs using gnulib’s
select probe. A failed close or unchanged rights limit also preserves membership.
Replacing a distinct target or actually reducing rights goes through revocation.

### IPv6 envelopes

The kernel stamps the socket kind. IPv6 stream/datagram kinds 5/6 use a 24-byte
peer address and a 32-byte datagram envelope. Both occupy formerly unused page
tails, preserving IPv4 offsets. A link-local scope names the admitted interface.
See [IPv6 sockets](network-ipv6.md#sockets-and-dispatch).

Grouped lanes use direct-interface ID 4. Retired per-socket ID 3 returns
`ENOTSUP` before publishing a mapping or request. Older libc can therefore
use the syscall path, as can newer libc on kernels without ID 4. The native
socket syscall layout stays the same.

## Qualification and limits

| Test | Evidence |
| --- | --- |
| `test-network-direct` | ASan/UBSan exercises the production owner transport, batch bounds, unchanged-publication no-replay, rights checks, malformed requests, wrong cancel tokens, expiry and detach. |
| `test-nic-multi[-uefi]` | Requires actual shared response sequences on both provider lifetimes and a four-chunk TCP completion. Checks copied/direct equivalence, vector/message I/O, metadata faults, signal reentry, raw fork, shared-VM/FD fallback, attenuation, close during an exposed read, mixed controls and a paused provider with unknown completion. |
| Binding regression matrix | Run BIOS/UEFI with AMD/Intel and one/two IOMMU engines, TCP/UDP peer and lifetime tests (including Linux/FreeBSD peers), full host and native userspace suites, required/AUTO/masked service profiles, stream/terminal regressions and ext2-root coverage. |

The N6 run on the Ryzen 9950X passed the eight VM profiles and both OS peers.
See `build/network-n6-final-validation.log`, `build/nic-multi/n6-*` and
`build/network-n6-qualification.json` for the matrix, peer identities and image
hashes. These checks establish functional behavior. Polling, readiness and
parking can still enter the kernel. Throughput has [separate measurements](network-benchmark.md).
