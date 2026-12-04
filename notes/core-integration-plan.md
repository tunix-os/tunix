# Core services and libc follow-up plan

Implementation record for the [core integration audit](../docs/core-integration-audit.md).
P1–P4 and F1–F4 are implemented. The audit records the measured outcomes
and the developer guides describe the current contracts. The original scope follows.
The fourth performance item in the audit summary covered three workloads.
Track them separately under F4 so each has its own baseline and decision.

## Policy and availability

**P1. Define the account writer's kernel authority.** Keep the signed
`user-srv` as the trusted writer of account files and home ownership. My
recommended policy is to disallow image replacement for this role. It already
uses pthreads and has a separate init-launched login worker. Check this under
the process image gate before exec preparation has effects. Preserve the
existing successful-exec role retirement contract for roles that allow exec.

Use one cold-path kernel predicate for minting ambient machine-administration
authority where the policy matches. Apply it to global tuning writes, power
control and the creation of raw storage and mount grants. Inventory network
management handle creation and other effective-root checks alongside these.
Keep operation-specific requirements (such as PID 1 for taking the power
button), ordinary inspection and possession of a narrowed FD explicit.

Test ordinary root, init, nonroot, confined root and the actual signed account
writer. For destructive calls test the admission predicate or a fixture that
stops before effects. Verify that a refused exec preserves the service and
that a permitted exec by another role still retires its bindings. Root DAC
over mutable system files remains a deliberate trust boundary.

**P2. Document and test the machine-administrator policy.** Membership in
`admin` designates a machine administrator. An authenticated member can
manage local accounts, including setting a password for the initially locked
root account. Document this in first-boot guidance and account-tool help.
Keep authorization in `user-srv`, tied to the invoking principal, conversation,
expiry and account revision, with a final check at publication. Finer-grained
administrative roles are deferred.

Test ordinary self-service, administrator edits of human and system accounts,
revocation between preparation and commit, and first-boot versus demo login.

**P3. Make login roster changes converge.** Have init retain pending retirement
by exact login/process incarnation. A small pending slot per physical VT
suffices if init waits for its close acknowledgement before reusing that VT
for another login. Other VTs progress independently. Retry a bounded amount
of work from the existing maintenance tick with a deadline/backoff. A missing
entry completes a close.

Treat provider replacement explicitly: its new roster
starts empty, and init reconciles surviving sessions using exact process,
terminal and generation evidence. Preserve the distinction between login
identity assignment and successful session admission. A repair concurrent
with a new login must neither preempt SESSION_OPEN nor recreate a retired
session. Fence responses by provider incarnation, and keep retries out of
the shell I/O path. Reset crash-loop backoff after sustained healthy service.

Test lost requests and replies, simultaneous VTs, PID reuse, provider loss
during admission, and repeated logout/relogin beyond the roster capacity.
Require eventual agreement with live sessions, continued service on unaffected
VTs and at most one roster entry per exact session.

**P4. Reserve discovery resources for supervised services.** Account for
controlled publication scopes and their listeners separately from ordinary
IPC. Size the protected capacity from the compiled launch profiles, with
bounded additional room for a replacement while the old scope retires.
Attach each charge to the object until its final release. Roll back partial
creation. Check listener backlog and underlying per-UID limits so a reserved
scope can actually publish. Keep role-instance, hardware and DMA budgets
independent. Retired objects still consume memory and retain their identities.

Fill the ordinary scope and listener budgets, then start and replace account,
storage and network providers. Include two NIC instances sharing a UID. Hold
old references, verify identity isolation, release them and check exact quota
recovery. Exercise repeated replacements at the protected limit and confirm
bounded refusal.

## Performance

**F1. Remove repeated work from libc descriptor dispatch.** Add a cheap atomic
load for an already-attempted negative cache entry. Keep the atomic claim on
the first enrollment so a signal handler can safely reenter. Share the socket
adapter row between scalar, vectored and message I/O. Preserve FD invalidation,
live-control checks, raw-fork/CLONE_VM behavior and unknown-completion handling.

Verify the warm regular-file negative path in the generated LTO and non-LTO
code. The audited x86-64 layout gives a concrete first target: removing one
duplicate row saves 8,320 bytes of TLS extent per thread. Compare small reads
and writes, alternating scalar/vectored socket calls and FD churn. Report
extent separately from resident memory.

**F2. Shorten stdio registry lock ownership.** Give registry walks a bounded
way to pin live streams, then flush each under its own lock after releasing
the registry. Establish membership at the start of a flush so concurrent
opens cannot prolong it indefinitely. Closing withdraws a stream and defers
reclamation until its last pin. Define how concurrent close, reopen and
pclose interact with an outstanding pin so the walker cannot use a closed or
reassigned FD. Preserve explicit recursive flockfile and error reporting.

Review prefork as part of the same change. Its current registry-to-stream
acquisition can still conflict with a thread holding a stream and creating
another one. Design a snapshot-and-revalidate freeze and child repair for
in-flight pins before adopting the new traversal. Avoid allocator-lock
inversion during fork preparation. Test an opener making progress while
output to a full pipe is blocked, a peer fork racing an explicitly locked
stream and an open, and concurrent flush/close/reopen/popen. Measure opener
latency and single-stream throughput.

**F3. Snapshot only the account data each request needs.** Dispatch status
and roster reads before constructing a database snapshot. Maintain setup and
degraded state from the authoritative store lifecycle, including repair and
restart. For password verification, copy the required account, target,
credential groups and revision under a short lock. Perform hashing and
secret wiping outside it and revalidate before admitting a result.

Keep a
full candidate database for edits. Serialize filesystem publication with
one writer gate, allowing readers to see a complete published revision.
Define the point at which canonical replacement becomes visible and how
failed projections put the service into degraded mode. An uncertain commit
must never be reported as a retryable no-effect failure.

Measure bytes copied, setup-file opens and p50/p95/p99 latency for status,
roster and login during a slow account edit. Status and roster should
perform zero full-database copies and zero setup-file opens in steady state.
Exercise revocation during hashing and failure on either side of canonical
publication. Compare ordinary authentication at the same hash cost.

**F4. Measure and address three workload-specific costs.**

| Workload | Proposed change | Acceptance |
| --- | --- | --- |
| Independent SQLite databases | Measure wakeups per lock acquisition and IRQ-off hold time. Index conflicts by inode and target wakes to changed inode waiters if cross-file contention is material. Keep cross-inode deadlock detection and revalidation when entering or leaving a wait. | Unrelated files stop waking each other's lock waiters. Same-inode exclusion, lock cycles, signal interruption, hardlinks, close/exec and WAL recovery still pass. Compare disjoint and same-database contention. |
| Idle PTYs with direct clients | Count idle wakeups per populated lane and measure first-byte and echo latency. If polling matters, use an owner-controlled armed notification with publish/arm/rescan ordering and a mediated wake on the sleeping path. Include real deadlines for outstanding read leases. Account for existing clients that cannot signal a new protocol. | No periodic millisecond wake on an idle lane whose clients support notification. Test simultaneous producers, close, lease expiry, service death and a noncooperating client. A client cannot suppress another's progress. Compare idle, typing and bulk throughput. |
| Many-file tpkg installs | Count syncs and elapsed installation time for packages with many siblings and with deep directory trees. Batch destination-directory fences per distinct pinned parent with bounded early flushes. Track newly created ancestors. Keep staged payload sync, committed WAL intent and the final directory fences ordered before intent retirement. | On the sibling workload, directory fences scale with touched parents or bounded batches. Interrupt normal publication and replay before and after each changed persistence boundary. Run offline ext2 checks and verify contents, inventory, config preservation and repeated repair. |

## Delivery and validation

1. Capture F1–F4 baselines on the current revision before modifying those
   paths. Record guest profile, LTO, vCPU/helper placement, sample counts and
   variability. Use sequential two-vCPU performance VMs, stable placement and
   no concurrent builds. Services keep scheduler-managed placement.
2. Land P1 and P2 as separate reviewable policy changes. Implement P4 before
   P3 so the roster recovery fixture can cover discovery under pressure.
3. Deliver F1, F2 and F3 independently. For F4 qualify each workload on its
   own. If the baseline shows negligible cost, record the result and retain
   the simpler implementation. Revisit quadratic network lanes separately
   before increasing the worker ceiling.
4. Run the focused tests with each change. Finish with native `test-userspace`,
   `test-user-service`, `test-login`, `test-storage-tools`, `test-pty` and
   `test-tpkg-tools`, applicable UEFI fixtures, multi-NIC replacement and
   required/AUTO/masked service-execution profiles. Report functional outcomes
   separately from timing. Update the corresponding developer guides as
   each contract lands.
