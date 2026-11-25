# Direct socket I/O

The built-in libc socket adapter uses process-bound shared pages for data I/O
while the kernel retains socket creation, control, FD rights, mapping lifetime
and poll aggregation. There is no provider-supplied executable code or automatic
library loading. [Network contexts](network-udp.md) select an exact provider;
[common dispatch](service-dispatch.md) owns enrollment and revocation.

Grouped owner lanes use direct-interface ID 4. The old per-socket layout's ID 3
is permanently retired and enrollment returns ENOTSUP before any mapping or
request publication. Older libc therefore retains syscall fallback; new libc also
falls back on kernels without ID 4. Native socket syscall layouts are unchanged.
Interface IDs identify wire contracts, not authority.

## Data path

`TU_INTERFACE_NETWORK` enrolls an existing Internet socket description. The
kernel publishes its kind, rights, flags and addresses in a read-only control
record. A process/provider group shares one request/response lane per logical
socket owner. The client writes requests; the provider writes responses.
Neither side can change the other's page or replace the control metadata.
The shared protocol is defined in `include/tunix/network_direct.hpp`.

Libc routes read/write, readv/writev, send/recv, sendto/recvfrom and
sendmsg/recvmsg through the reviewed adapter. TCP sends batch up to four ordered
896-byte chunks in one publication/completion. The owner submits the contiguous
bytes to TCP in one send. This avoids flushing each chunk as a separate segment
when TCP_NODELAY is enabled. A short send reports the accepted prefix across
chunk boundaries. For a larger connected TCP write, libc can enroll a
per-socket staging window on demand. The kernel checks the write right and
maps the pages writable to the client and read-only to the exact provider.
Libc copies the caller's prefix there before publication. The owner validates
the length against the trusted mapping and copies the accepted prefix into its
own retransmission buffer. The reply gives that byte count. The sender reuses
the window only after completion. Fork, revocation and peer loss follow the
same protected-mapping lifetime as receive windows. UDP sends remain atomic.
Each page carries at most 3584 payload bytes. Larger UDP sends **and receive
buffers** use the copied path, so the direct page limit cannot introduce extra
receive truncation. Unsupported flags/ancillary forms also retain native handling.
TCP may return a short count; callers must already handle partial stream I/O.

Owner workers copy request bytes into private storage before validating lengths,
counts, flags and operation. Kernel-only attachment commands bind immutable
endpoint/cookie/incarnation identities and mapping addresses. A shared request
selects a kernel-admitted membership of that exact lane, never an arbitrary socket
ID, another group, a control operation or a pointer. Completion echoes membership
identity as well as the lane sequence.
Kernel broker request IDs and owner-generated direct IDs occupy disjoint ranges.
An owner handles at most one batch per binding per turn, preserving bounded NIC,
timer and mediated-command work. Protocol state stays on the socket's owner,
independent of its selected NIC.

## Acceptance and copies

The client uses try-only arbitration. A signal handler or competing caller never
waits on a userspace lock held by an interrupted caller. Contention selects the
native path before publication. A full/empty direct operation may return EAGAIN
with proof of no effects; libc then uses the native path for blocking/nonblocking,
timeout and signal semantics. Once published, uncertain completion returns EIO
and poisons that credit. It cannot trigger fallback or automatic retry.

Receives reserve one datagram or stream prefix. Libc snapshots the response,
validates its bounds and performs recoverable payload, address and message-header
copies before committing the offer. A confirmed cancellation preserves data after
EFAULT. Failed cancellation reports EIO because preservation is uncertain. Bytes
already copied successfully are returned even if the commit reply is lost.
MSG_PEEK preserves the normal peek semantics; UDP MSG_TRUNC reports original
length. TCP SIGPIPE/MSG_NOSIGNAL behavior is retained.

A direct read lease lasts five seconds, measured from creation with a fresh clock
sample. Expiry or detach consumes an exposed non-peek lease rather than redelivering
possibly observed bytes. Expiry disables further requests on that binding; explicit
binding retirement and fresh enrollment restore admission. A timeout is not proof
that a send was unaccepted or that a UDP datagram will reach its destination.

A read offer does not block sends in the opposite direction. Competing reads
receive no-effect EAGAIN. Copied control operations wait for the owner's lease
sequence to advance, using an explicit no-effect rejection and the exact reply
sequence to avoid a lost wakeup. They neither expose internal EBUSY nor revoke a
reader merely to query the socket. Direct ACK/cancel needs no mediated operation
mutex, so it can release that wait.

Readiness retains the v1 envelope layout. The kernel snapshots its four state
fields, publishes a newer sequence under the broker lock, wakes mediated
waiters, and signals the matching endpoint's poll source. A newer sequence
can release a lease waiter even when its readiness bits stay the same.
The kernel records direct kicks by provider incarnation and enrolled logical
owner. After capturing the broker generation, the dispatcher takes pending owner
bits and checks copied-command availability. An idle direct kick needs no
message allocation. A kick racing the scan advances the captured generation.
The worker publishes the response sequence before checking the binding's kernel
waiter count. The matching waiter arms before rechecking completion. Only a
batch with a waiting client needs the completion-wake syscall.

## Lifetime and authority

The kernel retains at most 32 application/provider groups and 2048 live network
memberships, with member records allocated in 32-entry segments. Each group has
up to 512 append-only control records and 1/2/4/8/16 owner lanes, fixed by the signed
provider's startup declaration. It consumes three VM regions per peer: 32 KiB of
read-only control storage plus separate request and response arrays of one page
per lane. Only the kernel publishes the record and lane addresses. Owners admit
up to 512 direct memberships in dynamically allocated 32-entry ledger segments.

Closing or attenuating one socket closes its control record and coordinates its
individual service detach. The record never reopens or names another socket;
other memberships retain their rights. The last membership retires all group
mappings with the common prepaid inert-backing protocol. An uncertain detach
also refuses new membership in that group. Exhausted control records or retained
regions select copied I/O rather than reuse an exposed address.

Warm direct I/O and retirement allocate nothing. A published unknown operation
retains its lane's busy credit: other members of that lane fall back before
publication. Releasing one membership does not reset this shared credit. Once
all group memberships retire, a fresh group has fresh lanes. No request is
replayed to recover capacity. Lifecycle RPC uses a prepaid message envelope;
broker capacity is separately bounded.

FD close/replacement, attenuation, exec and process retirement use the common
revocation registry. Socket F_SETFL updates the read-only flags on every live
membership of that description. Direct offers always return promptly; a copied
retry checks the current file status before blocking. Toggling O_NONBLOCK on a
dup therefore preserves direct enrollment and consumes no extra mapping slots. Fork inherits permanently closed mappings at the same addresses;
fresh enrollment is required. Cross-process CLONE_VM/CLONE_FILES closes existing
admission and stays mediated until ownership is exclusive again. Confirmed detach
permits server-address reclamation; uncertain detach retains inert mappings.
A caller cannot restore authority by rewriting a shared page or retaining a pointer.

Provider loss closes only that incarnation's controls. Old descriptions never
retarget a replacement. Runtime shutdown joins workers and explicitly unbinds the
provider before destroying owner ledgers; unbinding permanently rejects that
incarnation's later enrollment. Its provider slot remains claimed until actual
role retirement, preventing slot reuse from resurrecting an old provider. Kernel readiness follows direct changes through
ordered owner publications coalesced per batch, preserving poll/select and copied/direct interoperability.

## Qualification and limits

`test-network-direct` exercises the production owner transport under ASan/UBSan:
batch bounds, unchanged-publication no-replay, rights, malformed requests, wrong
cancel tokens, expiry and detach. `test-nic-multi[-uefi]` requires a live direct
marker for both service lifetimes. It checks actual shared response sequences,
copied equivalence, vector/message I/O, metadata faults, signal reentry, raw fork,
shared-VM/FD fallback, attenuation, exposed-read close, mixed control/read progress
and a paused-provider unknown completion. TCP additionally requires an actual four-chunk shared completion.
The existing TCP/UDP peer and lifetime tests remain mandatory.

Run both IOMMU vendors with one/two engines under BIOS/UEFI, Linux/FreeBSD peers,
the full host suite, native userspace, required/AUTO/masked service profiles,
stream/terminal regressions and ext2-root coverage after binding changes.
This remains functional qualification: worker polling, readiness publication and
completion parking can enter the kernel. No zero-syscall, throughput or physical
NIC performance claim follows from shared pages; see
[network measurements](network-benchmark.md) for the separately qualified results.

The final N6 run passed all of these gates on the Ryzen 9950X, including the eight
platform profiles and both OS peers. Results are indexed in
`build/network-n6-final-validation.log`; network transcripts and peer identities
are under `build/nic-multi/n6-*`. `build/network-n6-qualification.json` records
source/image hashes. Doxygen builds with zero warnings.

## Wakes and file status

A grouped binding records the exact provider incarnation and logical owner.
A sleeping client publishes its waiter count and rechecks the completion
sequence before parking. The owner publishes the response before checking that
count. The dispatcher takes coalesced owner bits and pending copied-command
state after capturing its event generation; a racing publication forces a
rescan. Copied RPC completion wakes its slot and readiness wakes the endpoint's
waiters. Provider loss wakes every affected class. Ordinary file status changes
mirror into each enrolled control under the binding authority gate. Duplicate
FDs share the update and blocking fallback consults the open description.

## TCP receive windows

A bulk stream read may fund two extra mappings on its existing binding. The
kernel publishes their addresses in the read-only control record. The payload
is read-only to the client. Both peers can update the separate cursor. IPv4
and IPv6 share this protocol. Small reads can reuse a window already funded
by a bulk read. An unfunded socket continues using transactional offers.

The TCP owner publishes a prefix of contiguous received bytes. Its contents stay immutable while the owner appends to untouched suffix storage.
Libc claims its absolute cursor, performs checked scatter and message-header
copyout, then commits consumption with one compare-and-exchange. Peek and
failed copyout leave the cursor unchanged. The owner collects the committed
prefix before any competing reader, shutdown or release. It retains one byte
for ordinary delivery so a local read can never clear the last byte behind a
published poll event. Exhausting a batch hints the owner to refill it.

A competing operation excludes new claims before collecting the cursor. A
stalled claim has a five-second deadline after withdrawal begins. Expiry
disables that publication and prevents the reader from committing stale data.
An application can acknowledge only bytes within its own published prefix.
Protected mappings follow ordinary binding retirement and inert fork
inheritance. A child may still read its inherited socket through fresh enrollment.
Allocation failure preserves ordinary socket I/O. Windows are charged against
the existing protected-mapping budgets and allocated for one reader at a time
per socket.

## Descriptor probes

A successful `dup2(fd, fd)` validates the descriptor under the file-table lock
and preserves the same membership, flags and mapping addresses. This matters to
ports such as gnulib, which use self-duplication in select. Failed closes and
unchanged rights limits also preserve existing memberships. Replacement of a
distinct target, actual rights reduction, exec and descriptor-table sharing
still coordinate retirement under the enrollment gate.

## IPv6 envelopes

IPv6 stream/datagram kinds 5/6 use the same bindings, owner lanes and lifetime
protocol as IPv4. Their 24-byte peer and 32-byte datagram envelopes occupy
previously unused tails of shared pages, preserving all IPv4 field offsets.
Kernel-stamped kind selects interpretation; client memory cannot change family.
Link-local scope identifies the admitted interface. See [IPv6](network-ipv6.md).
