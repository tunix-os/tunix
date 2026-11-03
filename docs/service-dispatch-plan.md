# General service-backed libc dispatch

Approved direction: generalize the existing terminal dispatch machinery beneath
ordinary libc calls. Networking was an example, not part of this task. No new
vDSO, service-supplied executable injection, unrestricted plugin registry or
global service namespace is required. Initial adapters are built in so static
BusyBox and dynamic native applications use the same interfaces.

Status: the common libc dispatcher, kernel binding pool and terminal migration
are implemented. The independent service fixture and remaining qualification
are still in progress. See
[the authority audit](service-authority-audit.md) for checked boundaries and open work.
The user additionally requested an audit of accumulated permissions, capabilities,
namespaces and protocols throughout this work. That audit is a required part of
stage 1 and continues at each implementation boundary; it is not a separate claim
of complete security verification.

## Authority and protocol audit

For every public entry point, record the authority presented, where it is checked,
the object it authorizes, and the point at which an operation becomes accepted.
Trace both mediated and direct paths through the same transitions: delegation,
attenuation, dup/transfer, fork/clone, exec, credential/confinement changes,
namespace entry, close, provider death, explicit restart and final reclamation.
Include failure/copyout rollback and requests already accepted during revocation.

Classify each overlap as intentional layering, duplicated mechanism, inconsistent
policy, stale documentation or an unproven interaction. Record source references,
the intended invariant, proposed action and a regression that would detect a
violation. A source suspicion is not a confirmed vulnerability. Do not remove
apparently redundant checks until their distinct trust boundaries are understood.

| Existing mechanism | Responsibility to preserve | Interaction to audit |
| --- | --- | --- |
| Credentials, mode bits and ACLs | Pathname/object authorization and privileged-exec policy | Opening versus later operations; credential changes; scoped restrictions |
| Per-FD rights and capability mode | Explicit delegated operations and ambient-authority confinement | Derivation/transfer cannot amplify rights; fallback cannot recover denied authority |
| Mount namespace and FsContext | Selected topology/root/cwd/umask | A namespace ID grants nothing; entry does not retarget existing FDs or change credentials |
| Namespace-handle rights | Inspect/copy/join authority on a captured view | Inner rights and outer FD rights both constrain derived handles |
| Private IPC scopes | Explicit service-name lookup/publication authority | Names are scoped; file namespace membership does not imply IPC connection authority |
| Controlled connection directories | Delegated connection and supervisor-controlled replacement | Only authorized supervisor retargets discovery; old connections retain old identity |
| Signed image, active role and launch profile | Code provenance, active instance identity and compiled grant ceilings | Authentication alone grants nothing; ordinary exec/fork must not claim a role |
| Device admission and grants | Hardware ownership, isolation and retirement | No generic client adapter may bypass whole-group or provider-specific admission |
| Terminal/input/compatibility brokers | Subsystem policy and provider lifetime | Extract common mechanisms while retaining foreground, role and publication rules |
| Task, UID, FD, transport, mapping and role budgets | Bounded resource ownership at different scopes | Admission order, exact rollback, retained charges and explanation of effective limits |
| Loader and executable-image policy | Trusted source/lifetime of client code | Loading code must not confer endpoint authority or bypass secure exec/confinement |

Required composition rule: all applicable restrictions must hold; dispatch must
never choose the union of privileges available through different paths. However,
not every restriction is rechecked on every operation: preserve the existing
contract for already-open descriptions and already-accepted requests. Document
those acceptance boundaries instead of inventing blanket transitive revocation.

Produce a lock/ownership graph alongside the authority map. Short descriptor,
topology and index locks cannot span service RPC, user copying, VM changes or
final callbacks. Trace reference cycles before enabling transfer of new anonymous
objects. No new garbage collector or broad transfer permission is implied.

## Initial findings from source inspection

These are preliminary findings, not a completed audit.

- **Extract terminal-coupled mechanics (implemented).** `kernel/fs/vfs.cpp` invokes
  `terminal::direct::FilesChange`; `kernel/proc/userspace.cpp` invokes terminal
  retirement on process transitions; `Files` has `terminal_bindings` in
  `kernel/include/kernel/vfs.hpp`. Centralize reusable binding lifetime and
  descriptor-change mechanisms, retaining terminal foreground/session checks
  behind policy-specific interfaces. Avoid replacing these with a second parallel
  set of generic hooks that would require every lifecycle edit in two places.
- **Preserve distinct namespaces.** `kernel/sys/mount_namespace.cpp` implements
  topology capabilities; `kernel/ipc/services.cpp` implements scoped endpoint
  lookup. Neither is a substitute for the other. A future adapter must use its
  descriptor or explicitly delegated scope, not infer authority from paths or IDs.
- **Keep provenance separate from grants.** `service_image`, `service_policy`
  and `service_instance` answer different questions. Review repeated instance
  validation for safe consolidation, but retain both image/role checks and
  handle rights wherever they enforce separate conditions. Existing laboratory
  device managers and controlled OS-service launch are different admission paths;
  generic dispatch must not become an implicit bridge between their authorities.
- **Reconcile completion contracts before sharing a client implementation (implemented).**
  `userspace/libc/terminal_direct.cpp` currently reports handled/fallback with a
  boolean and uses terminal-specific ACK/cancellation. The reference client in
  `userspace/services/reference/client.hpp` has explicit accepted/terminal/unknown
  states but permits one event-loop owner and forbids signal-handler calls.
  Share proven protocol primitives, not an incompatible concurrency contract.
- **Explain overlapping budgets.** `kernel/fs/compatibility.cpp` admits four
  two-tree families; `kernel/fs/servicefs.cpp` limits retained instances to eight;
  the role profile independently permits eight per provider and sixteen overall.
  These limits constrain different lifetimes and are not automatically redundant.
  Retained backing can exhaust the global backend before role ceilings are reached.
  Audit rollback/error reporting rather than raising ceilings to make numbers match.
- **Repair documentation drift.** The AGENTS servicefs introduction still described
  userspace publication as unconnected; the source and later compatibility section
  already implement it. Correct that note now. Include role tables, API comments
  and historical pending-work descriptions in the continuing documentation audit.

Fix verified local defects within this work and test the violated invariant.
Changes to trust boundaries, delegation policy or revocation semantics require
explicit review. Unrelated larger redesigns become documented follow-up work;
the audit should not silently turn this into an OS-wide rewrite.

## Dispatch contract

Separate libc semantics, adapter selection, service-specific encoding, transport
and kernel authority. A bounded enrollment interface identifies the actual file
description, supported interface/version, effective rights, provider incarnation
and kernel-established mapping metadata. Services supply no executable callbacks
or trusted application pointers. A process-local adapter table selects approved
local implementations. Non-descriptor interfaces can later use explicit scopes.

The first implemented operations are existing read/write dispatch and explicitly
qualified controls. Kernel-backed files retain ordinary behavior. Poll/select
continue using kernel readiness aggregation; direct consumption must coordinate
with that readiness without lost wakeups. Preserve real FDs, shared descriptions,
per-descriptor rights, flags, raw syscall behavior and existing transfer limits.

Dispatch results distinguish not-submitted, rejected-without-effects, completed
and completion-unknown. Fallback is permitted only when the operation contract
proves that it cannot duplicate effects. Partial results, errno, interruption,
checked-copy failure and read ACK/cancellation retain operation-specific semantics.
Endpoint loss must never be treated as permission to replay an uncertain request.

Common bindings retain process/image/description/provider identity, bounded
mapping reservations and nonrecycled generations. Ordinary threads can use direct
I/O; cross-process CLONE_VM/CLONE_FILES initially use mediated paths. Fork inherits
closed direct mappings and reenrolls. Exec retires bindings. Restart does not
retarget old objects. Negative cache staleness can cost performance, not authority.

Never acquire an interrupted caller's userspace lock from a signal handler.
Try-only arbitration can fall back before submission. Reuse qualified hardware
waits plus kernel parking and preserve the lost-wakeup protocol. No implicit
dlopen or loader lock belongs on a signal-sensitive I/O path. Future optional
DSO adapters require explicit initialization and pins through active calls and
dependent bindings, followed by quiescent reclamation.

## Implementation stages and acceptance gates

1. **Audit and contracts.** Complete the authority/composition and lock/lifetime
   maps for touched paths; document discrepancies and proposed consolidation.
   Review every subsequent stage against those maps. No duplicated authority
   registry, lifetime hook or quota layer without an explicit reason.
2. **Common libc dispatch.** Extract bounded adapter selection, binding caches and
   explicit result states; retain terminal wire behavior. Provide internal native
   syscall entry points so IPC cannot recursively dispatch through itself.
3. **Common kernel binding lifecycle.** Extract enrollment, descriptor-change
   hooks, protected metadata, mapping retirement and accounting. Keep terminal
   authority and service-specific policy separate. Test each removed special-case
   hook through its common replacement before deleting the old path.
4. **Terminal migration.** Qualify direct/mediated equivalence, foreground changes,
   checked copies, cancellation, raw syscalls, reentrancy and provider death. Keep
   protocol-specific state where necessary instead of forcing one universal queue.
5. **Independent service fixture.** Add an opt-in bounded echo/byte-stream provider
   with a controlled factory and real service-backed FD. Exercise read/write,
   nonblocking behavior and readiness through copied and shared paths. No network
   stack or general hardware grant is introduced. Audit ownership before enabling
   anonymous transfer; preserve explicit refusals where cycles are not handled.
6. **Failure/concurrency qualification.** Cover reuse, attenuation, dup, fork/exec,
   raw clones, interrupted and faulting copies, close races, OOM, saturation,
   readiness races, stale replies, crash and restart. Include adversarial requests
   bypassing libc: client-side checks never replace server/kernel enforcement.
   Check warm-path allocations/crossings; use pinned measurements for speed claims.
7. **Integration and commits.** Run host sanitizer suites, sequential BIOS/UEFI
   userspace/terminal/fixture tests, ext2-root regressions and required hardware,
   AUTO and masked service profiles. Update source comments, AGENTS and architecture
   documents, record audit dispositions and commit validated stages. No push is
   implied. Remaining audit items must be explicit rather than declared resolved
   merely because the new dispatcher passes its functional tests.

Completion means that both terminal I/O and an unrelated userspace service use
the common dispatcher with equivalent mediated semantics, preserved authority and
bounded lifecycle. The audit additionally identifies intentional layering,
removes superseded mechanisms in touched paths and records unresolved findings.

## First libc slice validation

The common cache/result router and terminal adapter extraction passed the full
host suite, BIOS userspace, required MWAITX/AUTO/masked service execution, BIOS
and UEFI keyboard input (including reentrant read expiry), and AMD-Vi UEFI ext2
root persistence with clean e2fsck on the 9950X. Evidence is under
`build/dispatch-libc-*.log`; focused host dispatch tests are in
`build/dispatch-policy.log`. The interpreter host test now explicitly checks
native bootstrap I/O routing. These are functional results, not performance
measurements. Kernel-general enrollment and the second live provider remain next.

## Common kernel binding lifecycle

`kernel/ipc/service_bindings.cpp` owns bounded enrollment, mapping preparation,
FD/space pins, completion parking and retirement. Compiled backend policies
retain their authority gates and protocol callbacks. The registry in
`service_binding_registry.cpp` is a fixed set of policies, not a name service or
a source of grants. VFS close/replacement/attenuation and process transitions
now call this common lifecycle once. F_SETFL retains the owning policy gate
through description-wide withdrawal and flag publication. Terminal foreground
and session changes still withdraw only terminal bindings.

`TU_SERVICE_BINDING` reuses the existing service-control syscall. Its versioned
request selects an interface and a real descriptor; the interface grants no
rights. WAIT/KICK require the enrolled process and an identity allocated without
reuse within that interface. The interface/identity pair also fixes the original
provider incarnation through the retained binding. Legacy terminal enrollment
remains a wrapper over the same pool, preserving its binary request layout.

The existing protected VM primitives are now named service mappings; the USB
input/terminal link already used them. The VM quota is 128 retained **regions**
per address space, shared across these uses, not 128 three-page connections.
Each direct binding uses three regions and its policy pool permits 32 live
bindings. Exposed client regions remain permanently inert after retirement;
server aliases are removed after detach. Future providers must stop accessing
aliases before acknowledging detach and treat lost acknowledgments as failure,
never reconnect an old mapping to a new provider.

Kernel extraction validation on the 9950X passed the full host suite, live BIOS
userspace tests (including generic/legacy equivalence and rollback), required
MWAITX/AUTO/masked service profiles, BIOS and UEFI keyboard tests, AMD-Vi BIOS
USB shell, VT-d UEFI USB shell and AMD-Vi UEFI ext2-root persistence/clean e2fsck.
Logs are under `build/dispatch-kernel-*.log`. This qualifies functional behavior;
no performance or physical-machine result is implied.
