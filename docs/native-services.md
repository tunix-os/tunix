# Native application and service contracts

This guide is for native application and third-party service authors. Public ABI
headers are under include/tunix and userspace/include/tunix; the C++ reference
runtime is under userspace/services/reference. These are bounded native interfaces,
not a promise of Linux binary compatibility or a stable general plugin ecosystem.

## Choose the authority model

An ordinary service can use private IPC scopes, channels, shared objects and
explicitly delegated descriptors. It does not need a signed kernel role merely
to exchange data with clients. Create a private scope, publish an endpoint there,
and pass only the intended connection/descriptors to clients. Scope names are
not global pathname lookup and cannot recover authority lost through confinement.

Controlled hardware and trusted terminal/input/compatibility roles are different:
compiled launch profiles, authenticated images, whole-device-group admission and
resource ceilings govern them. Third-party code cannot select a numeric role ID
and acquire those privileges. Extending that trusted set requires kernel policy
and reviewed handoff integration; a general third-party service manager is not
implemented. See [service identity](service-identity.md) and
[device protection](device-protection.md).

| Mechanism | What it authorizes | What it does not authorize |
| --- | --- | --- |
| Descriptor rights | Operations on that descriptor | Global paths, sibling FDs, device ownership |
| IPC scope/directory | Scoped publication or connection according to its rights | Arbitrary global service names or other directories |
| Namespace inspect/copy/join handle | Its selected namespace operations | Mount management, credential changes or device grants |
| Service instance/PID/record ID | Identity comparison and stale-result detection | Connection, delegation or takeover by itself |
| Shared-object mapping | Access to admitted bytes with mapped permissions | Trust in peer-supplied pointers or executable code |

Attenuation is monotonic, not retroactive revocation: reducing one FD's rights
cannot erase authority already delegated through duplicates, admitted operations
or existing mappings. Capability mode restricts ambient lookup; acquire intended
resources first and pass narrowly scoped descriptors. Existing authority survives
unless its own lifecycle explicitly revokes it. Check the exact interface contract
before assuming exec inheritance: namespace handles and protected service handles
are mandatory CLOEXEC, while selected namespace membership survives exec.

## Establish a connection, then exchange work

For private endpoints use tunix_service_scope/listen/connect/accept from
`tunix/ipc.h`. For a controlled provider use its delegated connection directory;
querying an endpoint gives an identity snapshot, not a lease on its future owner.
Authenticate the expected peer/incarnation during setup. Reconnection creates new
connection state and tokens; it never replays the previous connection's unknown work.

The reference protocol uses HELLO/OFFER/READY before requests. Shared mode offers
exactly two attenuated payload descriptors; mutable queue/control ownership is not
implicitly shared. The wire encoder validates sizes, versions and identities;
Record and Setup are host representations, not structures to memcpy onto the wire.
See [execution protocol](service-execution.md) for exact layouts and limits.

ServiceClient is single-event-loop-owned, including shutdown. Submit success
creates a tracking token, not proof of server acceptance. Dispatch bounded batches,
inspect outcomes and release retained results. RequestResult::data is borrowed
until release or client destruction. Do not concurrently operate, fork-share or
call this client from a signal handler. Queued acceptance, execution and terminal
result publication are distinct states in Ledger; credit ownership spans them.

## Errors, cancellation and retry

Most native C syscall wrappers return -1 and set errno on failure. Do not apply
that rule indiscriminately: adapter registration returns a positive errno directly;
checked copies return the number of uncopied bytes; reference runtime helpers have
their own documented status/result contracts. Raw syscalls use negative native
errors. Always consult the declaration rather than guessing from an integer type.

A timeout, EOF, provider death or lost acknowledgement does not prove an operation
had no effects. Retry only when the protocol explicitly proves it was not submitted
or rejected without effects. UNKNOWN must be surfaced or reconciled at the
application level. Cancellation is a request, not proof of rollback. A fresh peer
identity cannot settle an old operation. Native shared reads use reservation/ACK
semantics so a failed destination copy can cancel delivery only after confirmation.

## Shared data, wakeups and lifetime

Validate peer-controlled lengths, sequence values, tokens and outcomes before use.
Never treat peer bytes as trusted pointers, callback addresses or authority. Use
kernel-enrolled protected control addresses and recoverable copy helpers where
required; a partially failed copy may already have changed a destination prefix.
The checked-copy API does not supply synchronization or retry semantics.

Publish work before notification. Notifications may coalesce or be spurious;
queue state is authoritative. Arm/recheck before parking, combine work events with
control/retirement and deadlines, and avoid periodic idle scans. Hardware waits
require runtime qualification, not just advertised CPUID bits. See
[synchronization](synchronization.md) and [dependencies](service-dependencies.md).

Stop producers and close admission before destroying queues, callback contexts or
mappings. Local SharedPool teardown does not revoke remote owners. Direct binding
release retires only the exact process-owned mapping identity, preserving the FD;
uncertain accepted operations still cannot be replayed. Hardware backing requires
DMA/IRQ retirement proof, not a timeout or process exit alone.

Named shared-memory objects can be resized while mapped. A truncated wait word
returns EFAULT; a regrown offset does not restore the old synchronization object.
Coordinate protocol layout changes explicitly. Fixed native payload objects and
protected service bindings retain their existing contracts. See
[shared-memory resize](shared-memory.md).

## Optional local adapters and filesystem views

Applications may explicitly load native DSO adapters and register callbacks with
`tunix/service_adapter.h`. Registration pins the callback dependency closure;
unregister closes admission and can return EBUSY until calls and cleanup drain.
Callbacks must meet the documented signal/reentry and checked-copy requirements.
Fork disables inherited registrations but retains their pins until exec/exit;
fresh libc-fork registrations use remaining slots. Raw fork retains the loader's
existing restrictions. Providers cannot install code in a client. See
[dispatch](service-dispatch.md) and [runtime loading](runtime-loader.md).

Namespace entry is process-wide and requires one kernel-visible task. It changes
pathname visibility, not previously opened descriptor authority. Optional /proc
and /sys views come from the signed compatibility factory, not arbitrary userspace
mount publication. See [namespaces](mount-namespaces.md) and
[compatibility views](observation-compatibility.md).

## Qualification before integration

Test malformed input, bounded resource exhaustion, interrupted setup, descriptor
attenuation/transfer, stale identity, provider death and retirement with active
users. Preserve known results and verify credits/pins return after successful
cleanup. Use the reference service demo and tests as executable examples; neither
its echo/transform protocols nor the signed stream fixture are general networking
or hardware-driver APIs. Keep native hardware and performance claims separate
from emulator functional results.


## Account control

The root singleton [user-srv](multi-user.md) owns canonical account/password
policy and copied control conversations. Inherit its connect-only directory via
`TUNIX_USER_FD`; it conveys discovery, not permission to edit accounts or establish
credentials. Peer stamps, revisions and exact login/process incarnations bind
admission. It has no part in steady-state terminal/network data transport.
