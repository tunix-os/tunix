# Direct socket I/O

The built-in libc socket adapter uses process-bound shared pages for data I/O
while the kernel retains socket creation, control, FD rights, mapping lifetime
and poll aggregation. There is no provider-supplied executable code or automatic
library loading. [Network contexts](network-udp.md) select an exact provider;
[common dispatch](service-dispatch.md) owns enrollment and revocation.

## Data path

`TU_INTERFACE_NETWORK` enrolls an existing Internet socket description. The
kernel publishes its kind, rights, flags and addresses in a read-only control
page. The client writes a request page; the provider writes a response page.
Neither side can change the other's page or replace the control metadata.
The shared protocol is defined in `include/tunix/network_direct.hpp`.

Libc routes read/write, readv/writev, send/recv, sendto/recvfrom and
sendmsg/recvmsg through the reviewed adapter. TCP sends batch up to four ordered
896-byte chunks in one publication/completion. Processing stops at the first
short write or error; the result is the accepted prefix. UDP sends remain atomic.
Each page carries at most 3584 payload bytes. Larger UDP sends **and receive
buffers** use the copied path, so the direct page limit cannot introduce extra
receive truncation. Unsupported flags/ancillary forms also retain native handling.
TCP may return a short count; callers must already handle partial stream I/O.

Owner workers copy request bytes into private storage before validating lengths,
counts, flags and operation. Kernel-only attachment commands bind immutable
endpoint/cookie/incarnation identities and mapping addresses. Shared requests
cannot choose another socket, issue control operations or supply pointers.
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

## Lifetime and authority

Each provider owner has 32 bounded ledger slots; the common kernel pool admits
32 live network bindings system-wide. Existing retained-region quotas still apply.
Exhaustion falls back to copied I/O. There is no userspace allocation on the warm direct
client path or during direct provider request processing. Lifecycle RPC uses a prepaid
kernel envelope so retirement can proceed without heap allocation.

FD close/replacement, attenuation, F_SETFL, exec and process retirement use the
common registry. Fork inherits permanently closed mappings at the same addresses;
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
NIC performance claim follows from shared pages; N7 covers performance work.

The final N6 run passed all of these gates on the Ryzen 9950X, including the eight
platform profiles and both OS peers. Results are indexed in
`build/network-n6-final-validation.log`; network transcripts and peer identities
are under `build/nic-multi/n6-*`. `build/network-n6-qualification.json` records
source/image hashes. Doxygen builds with zero warnings.
