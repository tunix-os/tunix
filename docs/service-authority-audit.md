# Service dispatch authority audit

This is a source-backed audit ledger for the approved work in
[service-dispatch-plan.md](service-dispatch-plan.md), not a claim of whole-system
security verification. Scope expands as each dispatch/lifetime path is changed.
No new authority is granted by selecting a libc adapter.

## Checked boundaries for the libc extraction

| Boundary | Source and acceptance rule | Disposition / regression |
| --- | --- | --- |
| Mediated descriptor I/O | `kernel/sys/files.cpp` requires READ/WRITE when pinning the description; `vfs::read/write` enforce access mode and backend availability | Keep the native path authoritative; terminal direct tests cover attenuation and raw syscall fallback |
| Direct enrollment | `kernel/ipc/service_bindings.cpp::Pool::enroll` takes the Files enrollment gate and backend authority gate, checks exclusive process ownership, foreground authority, terminal backend, access mode and per-FD rights | Shared cache supplies no permissions; existing direct tests cover foreign/shared contexts and flags |
| Positive cached pointer | Kernel-written control word, process/image/descriptor enrollment and protected permanent reservations | Preserve live checks and inert fork inheritance; host dispatcher tests check closed controls force reenrollment |
| Negative cached result | Libc hint only, reset by existing descriptor/fork/control wrappers | May reduce performance after raw FD changes, never bypass native checks; host cache tests cover resets |
| Credential/confinement change | `kernel/proc/credentials.cpp` serializes changes with the image gate; existing descriptor access is not globally revoked by capability mode or credential changes | Intentional existing-handle authority, not a missing blanket revoke; keep future adapter admission distinct from open-FD operations |
| Foreground/session changes | `terminal::Transition` and process job-control paths withdraw affected mappings before changing authority | Keep terminal-specific policy; common lifecycle must not omit these call sites |
| FD attenuation/replacement/close | `vfs.cpp` uses FilesChange to close direct access before descriptor mutation | Common FilesChange now owns the single mechanism; retain the enrollment gate and accepted-operation semantics |
| F_SETFL on shared description | `vfs.cpp` withdraws every direct binding of the description under terminal authority before flag publication | Deliberately wider than per-FD invalidation; do not replace with resetting one libc cache |
| Namespace-handle use | `kernel/sys/mount_namespace.cpp` checks outer IOCTL rights and inner INSPECT/COPY/JOIN rights; derivation preserves both ceilings | Intentional layering; libc registry introduces no namespace grant or pathname lookup |
| Scoped connection/publication | `kernel/ipc/services.cpp::get_scope` checks descriptor rights before unwrapping a connection directory; publication additionally checks publisher identity | Preserve both checks; provider names and advertised interface IDs cannot replace either |
| Controlled provider identity | Image verification, active role ledger and compiled launch ceilings are separate stages | Keep separate trust decisions; do not infer grants from the adapter's code identity |

Authority checks do not make arbitrary shared peer bytes trustworthy. Each adapter
must snapshot/validate protocol metadata and preserve its own acceptance rules.
No client address from a service response becomes a trusted copy destination.

## Lock and lifetime graph for the current terminal path

Enrollment: process image gate -> Files enrollment gate -> terminal authority
Transition -> VM topology. Descriptor mutation takes Files enrollment before
terminal authority. Foreground/session changes already hold terminal authority
and must not acquire the Files gate in reverse order. The short direct index lock
covers control closure and indexes only, never service waits, VM operations or
copyout. `F_SETFL` holds authority through description flag publication; releasing
it between withdrawal and publication would allow a stale-flag reenrollment.

The libc cache takes no locks and owns no destructible runtime object: it stores
addresses whose reservations survive until VM teardown. The per-adapter cache
rows prevent torn adapter/pointer pairing during signal reentry. Setting a probe
bit before enrollment prevents recursive enrollment through an interrupted call.
Request arbitration remains try-only in the adapter. Kernel mapping closure is
authoritative even when callers bypass libc mutation/fork wrappers.

## Protocol reconciliation in the first slice

The terminal wire protocol remains unchanged. The dispatcher distinguishes:

- Not submitted: native fallback is safe.
- Rejected without effects: fallback is safe only because this adapter/protocol
  explicitly proves no effects (terminal empty/busy read response).
- Completed: return bytes or errno; never probe a second adapter.
- Unknown completion: report EIO without replay, even if another route exists.

Terminal READ/ACK ownership and poisoned credits remain terminal-specific.
Already-copied input is returned even when ACK is lost; failed copy reports EFAULT
only after confirmed cancellation. Published write uncertainty remains EIO.
The reference ServiceClient retains its single-owner/no-signal contract; it is
not installed beneath libc. Loader bootstrap uses explicit native I/O and cannot
enter dispatch or require the application TLS cache before initialization.

## Kernel extraction dispositions

- Consolidated the terminal-only lifecycle into a fixed common binding registry.
  Terminal policy uses the same authority mutex as job-control transitions.
  There is one Files enrollment gate and one aggregate live-binding hint, not
  competing generic and terminal invalidation systems.
- Renamed the VM mechanism shared with USB input. Its 128-region address-space
  quota bounds both live and permanently closed reservations; the pool's 32-live
  limit bounds a different resource. Exhaustion falls back before submission.
- Both generic and legacy terminal APIs select the same pool. Generic requests
  validate version, exact size, all reserved fields and operation-specific
  inputs. Interface IDs and identities alone grant no authority across processes.
  Live tests check identical legacy/generic bindings, failed-copyout cleanup,
  foreign identities and malformed requests.
- Common callbacks retain the original terminal acceptance boundary: withdrawal
  closes admission, coordinates service detach and invalidates aliases before
  reclaiming physical backing. A request accepted before withdrawal may complete;
  libc must not replay an unknown result through the mediated path.
- Corrected stale service-role documentation to include the implemented
  compatibility role. No role ceilings or publication rights changed.

## Independent backend and failure-path dispositions

| Finding | Resolution and evidence |
| --- | --- |
| Enrollment took a provider gate before descriptor classification | Confirmed an attachment/diagnostic-output deadlock with the second worker. Pin and classify immutable file operations first; FilePin release occurs after policy unlock. The injected-detach probe prints during the next attachment and must complete. |
| Lifecycle hooks could take unrelated provider gates from an aggregate hint | Check actual indexed bindings under the short pool lock before entering a policy gate. Files enrollment exclusion prevents a new matching binding between check and withdrawal. Process retirement similarly skips empty policies under image/dying admission exclusion. |
| Unconfirmed detach allowed server VA reuse | Detach now reports confirmation. Prepare inert backing for both sides before publication; retain server VAs on uncertain detach. The fixture retains/writes a delayed response pointer after new enrollment and checks different addresses. |
| Repeated stream copy/ACK mechanics | Extracted service_stream_adapter.hpp, keeping concrete page types/opcodes, terminal policy and optional counters separate. Both backends exercise the shared implementation. |
| Anonymous stream descriptor transfer | A stream File contains only an immutable incarnation, with no outgoing file/process/table references. It is a transferable leaf; live SCM_RIGHTS tests preserve its attenuated rights. Scope/directory transfer restrictions are unchanged. |
| Confinement versus explicit service factory | OPEN uses the already-delegated connection directory's LOOKUP right and exact active role incarnation. Capability mode retains this explicit authority; no path lookup or namespace entry is performed. Live confined-child tests verify the composition. |
| Direct readiness versus native blocking | Shared completions publish sequence before kernel readiness/wakeup. Both routes consume the same FIFO/read leases. Full-buffer, poll and blocked-reader tests cover updates; subscription remains the existing kernel poll protocol. |
| Provider restart versus cached identity | Role revocation closes controls and pending RPCs before process destruction. Old Files retain an immutable broker incarnation and fail EIO after restart. Tests kill a stopped provider after publication and explicitly reopen through the supervisor directory. |

The new compiled stream role is a bounded qualification provider with no hardware,
mount, protected-name or launch grants. Its factory reuses controlled launch and
connection-directory validation; there is no new credential or discovery system.
The pool's role/VM/file pins and the provider's static slot storage bound pending
and retained work. Partial enrollment rollback and VM OOM coverage reuse the
common mapping implementation, with live reservation-exhaustion fallback coverage
for the independent backend. This does not claim exhaustive injected OOM at every
allocation site or all possible multi-provider dependency cycles.

## Boundaries deliberately not collapsed

Mount topology, IPC lookup scopes, outer FD rights, namespace-handle rights, role
identity and compiled ceilings protect different objects and transitions. They
remain conjunctive. Credentials govern pathname/open and privileged-exec policy;
already-open descriptor authority is not blanket-revoked by credential changes.
The compatibility backend's retained-instance/family limits and role ceilings
count different lifetimes and remain independent. No new quota replaces them.

Loader/image policy and hardware device admission are preserved, not declared
comprehensively reaudited. A future dynamic adapter still needs explicit loading
and lifetime pins, and a future multi-provider graph needs dependency/deadlock
policy. Neither is required for the two fixed protocols implemented here. The
reference service client's stricter concurrency contract remains distinct; this
audit does not silently make it signal-handler safe.
