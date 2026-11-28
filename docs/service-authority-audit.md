# Service dispatch authority audit

This records the completed source review of the implemented authority boundaries
in [service-dispatch.md](service-dispatch.md), extended on 2026-11-03 to
image admission/runtime loading, device grants, service dependencies and binding
allocation failures. It is not whole-system security verification or an exhaustive
review of hardware drivers. No new authority is granted by selecting a libc
adapter. Future providers must be reviewed against these same boundaries.

## Checked boundaries for the libc extraction

| Boundary | Source and acceptance rule | Disposition / regression |
| --- | --- | --- |
| Mediated descriptor I/O | `kernel/sys/files.cpp` requires READ/WRITE when pinning the description; `vfs::read/write` enforce access mode and backend availability | Keep the native path authoritative; terminal direct tests cover attenuation and raw syscall fallback |
| Direct enrollment | `kernel/ipc/service_bindings.cpp::Pool::enroll` takes the Files enrollment gate and backend authority gate, checks exclusive process ownership, backend eligibility, access mode and per-FD rights; terminal eligibility additionally requires foreground authority | Shared cache supplies no permissions; existing direct tests cover foreign/shared contexts and flags |
| Positive cached pointer | Kernel-written control word, process/image/descriptor enrollment and protected permanent reservations | Preserve live checks and inert fork inheritance; host dispatcher tests check closed controls force reenrollment |
| Negative cached result | Libc hint only, reset by existing descriptor/fork/control wrappers | May reduce performance after raw FD changes, never bypass native checks; host cache tests cover resets |
| Credential/confinement change | `kernel/proc/credentials.cpp` serializes changes with the image gate; existing descriptor access is not globally revoked by capability mode or credential changes | Intentional existing-handle authority, not a missing blanket revoke; keep future adapter admission distinct from open-FD operations |
| Foreground/session changes | `terminal::Transition` and process job-control paths withdraw affected mappings before changing authority | Keep terminal-specific policy; common lifecycle must not omit these call sites |
| FD attenuation/replacement/close | `vfs.cpp` uses FilesChange to close direct access before descriptor mutation | Common FilesChange now owns the single mechanism; retain the enrollment gate and accepted-operation semantics |
| F_SETFL on shared description | `vfs.cpp` withdraws every direct binding of the description under its backend authority before flag publication | Deliberately wider than per-FD invalidation; do not replace with resetting one libc cache |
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

- Consolidated the terminal-only lifecycle into a common binding registry that
  allocates records on enrollment.
  Terminal policy uses the same authority mutex as job-control transitions.
  There is one Files enrollment gate and one aggregate live-binding hint, not
  competing generic and terminal invalidation systems.
- Renamed the VM mechanism shared with USB input. Its RAM-derived page budgets
  cover live and permanently closed reservations. Providers
  retain their own admission policy, including the stream fixture's 32 clients.
  Exhaustion falls back before submission.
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
The pool's VM/file pins, the provider's role lifetime and its static slot storage
bound pending and retained work. Live reservation-exhaustion tests cover mediated
fallback for the independent backend. The allocation matrix below additionally
checks the complete pool enrollment and withdrawal path.

## Extended authority review

The remaining boundaries were traced through their current implementations. No
additional authority bypass was confirmed in this pass. The changes are stronger
failure-path coverage and a correction to the stated image-trust guarantee, not
a new executable-memory or delegation policy.

| Boundary | Source and acceptance rule | Disposition / regression |
| --- | --- | --- |
| Path permission versus open-description authority | `vfs.cpp::permitted`, `credentials.hpp::Credentials`, `posix_acl.cpp::PosixAcl::allows` and ext2 authorization use credential snapshots, directory search checks, mode/ACL precedence and mask limits | Keep DAC/ACL admission separate from later FD rights; credential changes do not retroactively close admitted descriptions. Host ACL tests and live privileged-exec cover the shared policy. |
| Mount restrictions versus executable sources | `vfs.cpp::image` and `open` enforce noexec before image admission; `image.cpp::snapshot` retains immutable bytes/metadata under a source lease | DSO snapshots require read permission; executable/interpreter snapshots require execute permission. Both copied O_IMAGE and leased O_IMAGE_SOURCE opens enforce noexec. A readable noexec file is not a confidentiality boundary or a ban on copying bytes into anonymous executable memory. |
| Privileged exec versus service identity | `exec_policy.hpp::exec_identity` applies nosuid/no-new-privileges before saved-ID/secure-exec preparation; `userspace.cpp::execute_image` prepares replacement VM/FDs before retiring devices, role and bindings | Successful ordinary exec receives no service role even for a signed source. Preparation failures preserve the old role. Secure path admission requires root-owned, non-writable ancestry/target and rejects symlinks. Privileged-exec and service-launch tests exercise these distinct transitions. |
| Namespace derivation and entry | `mount_namespace.cpp` intersects outer IOCTL and inner handle rights; `userspace.cpp::enter_fs_context` uses the image gate, checks one actual task, confinement and active role | A new view cannot recover pathname authority after confinement. Root/cwd remap by captured view identity; existing FDs retain their old attachment. Namespace and compatibility tests cover attenuation, cloned views and provider retirement. |
| Runtime loader registry versus authority | `libc/loader.cpp::allowed`, staging and reclamation; `ldso/load.hpp` and `protection.hpp`; native MMAP/MPROTECT in `syscall.cpp` | Corrected documentation: active-role refusal is libc loader policy, not executable-code sealing. Native VM still permits anonymous executable pages/RW-to-RX under W^X. Kernel grant checks must tolerate a compromised signed service. |
| Loader lifetime versus dispatch lifetime | Loader handle/dependency/relocation/TLS-destructor pins; callbacks outside the registry gate; quiescent group reclamation | Explicit loadable adapters now pin their callback dependency closure, close admission before retirement, and retain pins on incomplete cleanup. Inherited registrations are disabled and pinned until exec/exit; see service-dispatch.md. Raw dlsym pointers and atexit callbacks are application-managed, not implicit pins. Live loader tests exercise actual unmapping and reload. |
| Device name/handle versus hardware authority | `device/admission.cpp::GroupClaims`, `device/runtime.cpp` manager/owner incarnation and image checks, one-use launch tickets, `service_instance.cpp` charges | Immutable catalog epoch, whole-group ownership, reviewed provider, IOMMU unit coverage and compiled policy remain conjunctive. Generic dispatch never enters or bypasses this grant path. Live device tests cover delegated ownership and failed-copyout rollback. |
| CPU detachment versus hardware reclamation | `runtime.cpp::detach_cpu` and retirement worker; `device/contract.cpp::Lifecycle` retirement evidence; grant destruction releases the separate service charge | Removing CPU mappings is not proof that DMA or stale interrupts stopped. Uncertain retirement retains backing, group ownership and charges. Quarantine tests exercise retained charges and reuse of an independent peer. |
| Legacy PIT permission versus PCI grants | `credentials.cpp` only permits attenuation of the PIT bit; `irq/user_irq.cpp` checks it for bind/wait/ack and retains owner/generation checks | This narrow bootstrap IRQ API is an intentional legacy boundary, not another way to acquire PCI/MMIO/DMA grants. Unbind remains possible after permission loss. Keep it narrow; future device support belongs in the grant model. |

The image-trust correction matters even though it does not establish an escalation:
an authenticated process already executes with its assigned authority. Loading
different instructions must not confer additional grants. Stronger continuous
code integrity would require a separately designed VM/image policy; refusing
`dlopen` alone cannot supply it.

## Dependency and callback review

The implemented provider graph has the following synchronous dependencies:

| Provider | Work while serving a request | Cycle avoidance |
| --- | --- | --- |
| Terminal | Kernel output/cell, clock, signal and reply APIs; consumes the private input ring | Does not send ordinary terminal read/write requests to itself. Input consumption uses bounded snapshots, not an RPC back to input. |
| Input | Kernel report/output APIs and a bounded input-to-terminal ring | Ring overflow records loss instead of waiting for terminal consumption. Diagnostic output in test builds can use the terminal, whose ring consumption never waits for input service execution. |
| Stream fixture | In-memory FIFO; kernel reply/readiness; injected attachment diagnostic writes to terminal | Immutable descriptor classification avoids taking the stream policy gate for terminal I/O. Terminal does not call the stream provider. |
| Compatibility | Native hardware/system observation queries and bounded formatting | No servicefs pathname lookup while generating a servicefs reply. Mount publication and request/reply use separate kernel entry points. |
| EDU/NIC/reference services | Explicit kernel device or IPC operations plus configured client/service transports | Grants, readiness and shutdown have their own lifetimes; no implicit dispatcher lookup or provider restart is inserted into a device operation. Reference clients retain their documented single-owner/no-signal contract. |

`servicefs.cpp::prepare` releases its short instance lock before waking/waiting for
the provider. `vfs.cpp::open` invokes `open_unlocked` after namespace traversal and
before FD publication. Reply staging allocates/copies outside the broker lock,
then revalidates the request ID; cancellation removes the slot, so late replies
cannot populate a replacement open. Retirement closes requests before removing
all namespace attachments. Completed snapshots and retained old directories do
not reconnect to a new provider.

Loader constructors, finalizers and TLS destructors run outside the registry gate;
they may still create application-level dependencies. Process image and Files
enrollment gates, and each backend's sleepable authority gate, can span provider
coordination. Descriptor-table, topology and pool-index spin locks cannot. The
current acyclic provider dependencies and bounded cancellation are material to
progress: they are not a general deadlock detector. Before a new provider makes
synchronous calls into another provider, extend this graph and review callbacks,
shared process/table ownership, cancellation and lock ordering. Timeouts alone do
not make replay of an accepted request safe.

## Allocation and rollback qualification

`kernel/tests/service_bindings.cpp` now drives the production `Pool`, descriptor
pins, VM regions, page tables and prepared inert backing. Synthetic callbacks
stand in only for the peer and output copy. Bootstrap-only frame and metadata
budgets sweep every successive allocation cutoff through first success, while
separate cases fail physical backing, owner pinning, attach, output copy,
activation and detach confirmation. No userspace task exists during these tests;
the controls are compiled out with SELF_TESTS=0.

The current matrix runs 38 cases. It checks zero live mapping/binding charges,
exact file/Files/Space references, empty pool rows, matching attach/detach attempts,
and exact physical-page recovery after final VM destruction. Published client VAs
remain inert; unconfirmed server VAs also remain inert. Successful withdrawal
runs with frame and metadata allocation budgets at zero. The test runner requires
the matrix completion marker; merely reaching a shell is insufficient.

This covers the enrollment transaction and its cleanup boundaries, rather than
claiming injection at every heap allocation across the OS. Existing namespace,
image, device and instance-ledger tests cover their own allocation/copyout and
retained-charge boundaries.

## Validation of the extended review

Executed on the Ryzen 9950X with the maintained QEMU fork and KVM. VM runs were
sequential. Logs are under `build/audit-*.log`; these are generated evidence, not
tracked source. All final runs passed:

| Command/profile | Evidence |
| --- | --- |
| `make -j32 test` | Full host suite, including sanitized ACL, loader, dispatcher, namespace, device-admission and instance-ledger tests |
| `make -j32 test-userspace USER_TEST_CPU_PM=1` | 38 binding failure cases; live namespaces, permissions, terminal dispatch, raw syscall/fork behavior and dynamic loader suite |
| `make -j32 test-service-stream` | Independent provider authority, descriptor transfer, unknown-result/restart and delayed-pointer regression |
| `make -j32 test-compatibility-service USER_TEST_CPU_PM=1` | Signed publication, scoped views, sysctl and provider restart |
| `make -j32 test-process-info-uefi USER_TEST_CPU_PM=1` | Production UEFI loader scopes/TLS/fork/destructors/reclamation and accounting |
| `make -j32 test-privileged-exec IOMMU_TEST_VENDOR=amd` | Disk credential/secure-exec policy with writable ext2 and clean host e2fsck |
| `make -j32 test-device-userspace IOMMU_TEST_VENDOR=intel` | Real emulated DMA/IRQ ownership, isolation, invalidation and userspace grant lifecycle |
| `make -j32 test-service-device-quarantine IOMMU_TEST_VENDOR=intel` | Reaped role retains hardware charges; independent role can restart |
| `make -j2 test-service-execution SERVICE_TEST_WAIT=mwaitx USER_TEST_CPU_PM=1` | Qualified common-TSC, 1508 worker/175 dispatcher hardware attempts, zero PAUSE fallback |
| Same service target with `SERVICE_TEST_WAIT=auto USER_TEST_CPU_PM=1` | AUTO service execution and lifecycle |
| Same target with `SERVICE_TEST_WAIT=auto USER_TEST_CPU_PM=0 USER_TEST_CPU=host,migratable=off,-mwaitx,-waitpkg` | Masked fallback: zero advertised/usable wait features and zero hardware attempts |

The final self-test asserts each injected error and callback boundary as well as
reclamation. The VM builds also passed the GPR-only instruction audit. An initial
test-only braced-list build error was corrected to a freestanding array before
rerunning the masked profile; it was not a runtime failure.

## Boundaries deliberately not collapsed

Mount topology, IPC lookup scopes, outer FD rights, namespace-handle rights, role
identity and compiled ceilings protect different objects and transitions. They
remain conjunctive. Credentials govern pathname/open and privileged-exec policy;
already-open descriptor authority is not blanket-revoked by credential changes.
The compatibility backend's retained-instance/family limits and role ceilings
count different lifetimes and remain independent. No new quota replaces them.

The scoped audit is complete for the implemented dispatch and its adjacent
authority/lifetime contracts. Loadable registration and bounded asynchronous
dependencies are implemented; see [dispatch](service-dispatch.md) and
[dependencies](service-dependencies.md). Arbitrary provider dependency graphs
and executable-code sealing remain separate design gates. The reference
service client's stricter concurrency contract remains distinct; this audit does
not silently make it signal-handler safe. Hardware evidence here remains QEMU/KVM
functional coverage; this pass does not qualify new physical platforms.

## N6 socket binding extension

Socket attachment now receives the pool's pinned immutable file, allowing the
backend to stamp endpoint/cookie/incarnation without a second FD lookup. The
control page's backend metadata reports socket kind; it grants no additional
rights. The network backend joins the existing Files/image/F_SETFL hooks and
uses incarnation-filtered disconnects rather than closing unrelated providers.
Lifecycle RPC has prepaid storage and confirmed detach remains the only proof
that peer addresses may be reclaimed.

Shared clients can submit only bounded data batches and decisions for their own
read offer. Owner snapshots validate lengths/flags before protocol calls; neither
shared request nor reply supplies an application pointer or endpoint identity.
Receive payload and metadata copies precede commit. Expiry/detach consumes an
exposed non-peek offer; unknown publication never authorizes fallback. Live tests
cover raw fork, shared VM/files, attenuation, signal reentry, exposed-offer close
and a suspended provider, supplementing the common binding allocation matrix.

Mixed copied/direct operations retain protocol ordering: read leases allow opposite
direction sends, competing reads return EAGAIN, and copied controls wait only after
an explicit no-effect rejection. The reply's owner sequence prevents lost wakeups;
ACK/cancel does not need the mediated operation mutex. Disconnected provider slots
remain claimed until role retirement so reuse cannot resurrect a prior incarnation.

## Local account/login integration

[Account control](multi-user.md) reuses numeric credentials, process incarnations,
scoped local IPC and per-process filesystem views. Namespace-local passwd/group
records are descriptive; the provider authenticates against its own private
canonical store. Connection-time peer stamps retain descriptor authority rather
than continuously tracking credentials, so privileged login conversations close
before the shell receives its final IDs. Administrator authorization is checked
inside user-srv; successful account edits do not elevate the client process.

Role 9 is an explicit singleton root exception for conventional account files,
with no device/input/general-launch grants. This is broad trusted DAC authority,
not fine-grained filesystem confinement. Login identity is separate from POSIX
SID and effective UID, so account switching, detached jobs and simultaneous
logins do not share a per-UID logout identity.

The audit found that a foreign session could retain an ordinary physical TTY FD
across logout. Physical terminal descriptions now capture a separate hangup
epoch; logout withdraws bindings, resets devfs ownership and retires that epoch
before the next session. Foreground job changes retain descriptions. Native
regressions cover stale reads/writes/control/poll and immutable kernel boot sinks.
