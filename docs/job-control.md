# Job control and the userspace terminal service

Approved scope: kernel sessions/process groups and terminal authority; userspace
line processing from its first service implementation; direct userspace transport
where authority can be enforced. BusyBox stages 3–4 are preserved; normal shell
installation (5–6) follows this detour. This document distinguishes work in
progress from runtime functionality. No new shell behavior is claimed yet.

## Delivery sequence

1. Extend the existing identity registry with sessions, setsid/getsid, transactional
   setpgid validation and same-session SIGCONT permission. Qualify inheritance,
   leaderless lifetimes, cross-session refusal and identity reuse in native tests.
2. Introduce explicit terminal identity, session ownership, foreground groups and
   native tty-control ABI. Add controlling-terminal acquisition/O_NOCTTY and
   /dev/tty. Init establishes the interactive session; services do not acquire it.
3. Implement the line discipline in userspace, with bounded canonical/noncanonical
   queues, editing/echo, termios changes and ISIG events. Test production state
   transitions on the host before service integration. Remove kernel line
   processing when the service becomes the normal backend; do not maintain two
   production disciplines. Kernel diagnostic output remains independent.
4. Launch the supervised terminal service through reviewed signed-role policy.
   Wire PS/2 input and console output to scoped endpoints, service-backed VFS I/O,
   readiness, flush/configuration barriers and failure/hangup handling.
5. Add direct shared transport and libc dispatch with authority-safe enrollment,
   backpressure, cancellation, fork/exec/dup/transfer and syscall-path coherence.
6. Complete orphan-group/hangup behavior, stopped-thread accounting, and background
   read/write/control rules. Enable ash job control in the disposable fixture and
   qualify Ctrl-C/Ctrl-Z, pipelines, jobs/bg/fg and terminal-mode restoration.

## Ownership and synchronization

Reuse user_registry.cpp's indexed identities and group membership. A group owns a
session reference; IDs remain reserved while their objects require them. Process
relationship mutations use the existing short relationship lock. Allocate first,
validate and publish atomically, reclaim outside locks. Exec/group mutations must
agree on their commit order. Queue/relationship/task lock order remains explicit.

The kernel owns terminal identity, controlling session, foreground group and
service binding generation. Userspace owns editing, echo, byte transformations,
termios-driven processing and pending line data. The service gets terminal-scoped
signal-event authority, never unrestricted permission to signal arbitrary PIDs.
Terminal event targeting, background-access restrictions and session permissions
are kernel decisions. PS/2 hard IRQ remains bounded and allocation-free.

Kernel waits must not hold descriptor, file-position, terminal-state or process
relationship locks. Every asynchronous operation has an owning enrollment until
completion/cancellation. Failure revokes the binding and wakes waiters; restarting
creates a fresh generation, without replaying uncertain writes or keystrokes.

## Direct transport is an authority boundary

A shared ring is not proof of the writer's PID. Ordinary transferable/inheritable
shared objects alone cannot enforce foreground-process access. Requests must not
trust client-supplied PID, group, credentials or generation as authorization.

The direct path needs kernel-established process-specific enrollment and ordered
revocation: stop service admission, retire in-flight accesses, invalidate old
access, then commit a new foreground/configuration epoch. Fork, cross-process
CLONE_VM, descriptor transfer and exec require explicit treatment. Where a private,
revocable enrollment cannot be established, use the syscall path to the SAME
service rather than relaxing protection. No silent data-path bypass for raw
syscalls. Old input mappings must never receive new foreground input.

Configuration and flush acknowledgments define completion. Buffer capacities and
request credits are bounded; no unbounded allocation per keystroke. Direct
requests can avoid kernel entries while runnable; parking/wakeup, authority
changes and endpoint setup remain kernel operations. No performance claim before
measurement with verified placement and actual hardware-wait qualification.

## Validation gates

Native process/session tests, host line-discipline/protocol tests under sanitizers,
and adversarial client tests precede interactive qualification. Cover malformed
requests, stale generations, service death, queue saturation, interrupted I/O,
failed copyout, PID reuse, concurrent fork/exec/exit, blocked/ignored job-control
signals and orphan transitions. Preserve existing namespace/descriptor/service
limits. Run BIOS and UEFI KVM fixtures sequentially, debug and production profiles,
Bash/keytest regressions and MWAITX/AUTO/masked service execution. Keep logs and
runner evidence under BUILD_DIR. PTYs, extra terminals and rendering services can
reuse these contracts but are not prerequisites for the initial console service.


## Implementation checkpoint

The session foundation is implemented in user_registry.cpp and exposed through
setsid/getsid. Session references follow group lifetime; ID records reserve the
SID through leader exit, and group mutations validate parent/exec/session state
under the relationship lock. Session creation and mutation retain capability-mode
restrictions. Same-session SIGCONT permission applies to process/group and native
thread-directed delivery without relaxing other signal permission checks.
Native identity tests cover inherited sessions, session-leader restrictions,
cross-session group refusal, leaderless SID reservation under PID churn and
same-session/cross-session SIGCONT with different unprivileged UIDs.

The service-private line engine is in userspace/services/terminal/discipline.*.
It has 4-Ki-token input, 256-byte line and 8-KiB output bounds, retaining the
existing fixed eight-space input tab policy. The larger output bound lets a
full line of tabs be erased without permanently exceeding queue capacity.
It supports peek/acknowledge input and output, explicit backpressure, canonical
record boundaries, EOF, noncanonical VMIN 0/1, editing, output transformation,
signal events and NOFLSH. Zero special-character values disable them. No timer,
Unicode editing or signal authority is implemented inside the engine.
The settings structure is service-private, not a new public termios ABI.

`make test-terminal-discipline` runs the production engine under ASan/UBSan and
compiles it with native userspace flags. The native userspace suite checks session
behavior. The engine is not yet linked into a running terminal service. The old
kernel terminal remains active until the service cutover; this is temporary
migration state, not a second intended production backend. The controlling-terminal control plane described below is now implemented.
Service launch/transport, direct-path enrollment, automatic orphan-group
transitions, data-path hangup and interactive shell job control remain outstanding.

Validation for this checkpoint is retained in BUILD_DIR/job-control-results.json
and job-control-*.log: native userspace/session tests, sanitizer/native compilation
of the line engine, required MWAITX (actual hardware attempts, zero PAUSE), AUTO,
masked fallback, UEFI controlled-service launch, Bash/PS2 and production service
demo all passed. These are functional emulator checks, not performance evidence.
The UEFI runner initially exhausted GRUB memory at 128 MiB before kernel entry;
service tests now use SERVICE_TEST_MEMORY=512M by default and the retry passed.


## Controlling-terminal control plane

`TerminalAuthority` is boot-owned for the initial console. Session ownership,
foreground group and binding generation are serialized by the existing process
relationship lock. Terminal group pins additionally reserve the numeric ID after
its group becomes empty; tcgetpgrp cannot accidentally identify a reused PID.
Session references and group pins are reclaimed after unlocking. No signal posting,
checked user copy or sleeping callback occurs under the relationship lock.

`tcgetpgrp`, `tcsetpgrp` and `tcgetsid` use checked native ioctls. Queries require
that this terminal belongs to the caller's session. Handoff requires a group in
that session. An unblocked/unignored SIGTTOU stops a non-orphaned background
caller group; default-stop continuation retries this terminal syscall. A caught
handler observes EINTR unless SA_RESTART is set. Orphaned background control
returns EIO; blocked or ignored SIGTTOU permits the control operation. Current
orphan checks examine only the selected group's members on this infrequent
control path. Maintained orphan accounting is still required before hot-path
read/write enforcement and automatic orphan transition signals.

`/dev/tty` is a mode-0666, session-checked alias (ENXIO without ownership).
Descriptors retain the physical terminal association; transferring/inheriting one
does not confer controlling-session authority. `/dev/tty0` can automatically
acquire an unowned terminal for an ordinary session leader, unless O_NOCTTY is
specified. The nonfailing VFS `opened` callback runs only after successful FD
publication, outside namespace/descriptor locks. Failed opens do not acquire.
`/dev/console` never implicitly acquires; TIOCSCTTY with argument zero provides
explicit acquisition. Nonzero arguments and terminal stealing are refused.
Controlled roles, including init, never acquire through these operations, and
capability mode cannot mutate foreground ownership. Interactive fork children
have no controlled role and can establish their own terminal session.

Closing descriptors preserves session ownership. Session-leader exit detaches
ownership, advances the generation, and signals the retained foreground group
with SIGHUP then SIGCONT. A new session can then acquire the terminal. This does
not yet flush/reset the old kernel line queues or provide service transport
hangup semantics: those are part of the userspace-service cutover. Normal init
has not yet been switched to establish its interactive child's controlling tty.

Native terminal_control_tests cover no-ctty/explicit/automatic acquisition,
failed-open rollback, cross-session and confinement refusals, nonleader refusal,
SIGTTOU stop/continuation retry, orphan EIO, ignored-signal reclaim, retained empty
foreground IDs, close persistence, leader-exit HUP/CONT and reacquisition. The
existing kernel line discipline remains transitional; these control tests do
not claim background read/write enforcement or interactive ash job control.

Normative references: [POSIX tcsetpgrp](https://man7.org/linux/man-pages/man3/tcsetpgrp.3p.html)
and [POSIX tcgetpgrp](https://man7.org/linux/man-pages/man3/tcgetpgrp.3p.html).

Control-plane validation is retained in BUILD_DIR/terminal-control-results.json
and terminal-control-*.log. Native control tests, explicit MWAITX (hardware
attempts, zero PAUSE), AUTO, masked fallback, UEFI service launch, Bash/PS2,
production service demo and UEFI keyboard/rendered-pixel checks passed. One UEFI
run timed out in firmware before kernel entry; the identical retry passed and
the initial log is retained separately. The final native run additionally checks
caught SIGTTOU/EINTR and failed user-copy preservation of foreground state.

## Read-delivery transaction foundation

The service-private `transactions.*` layer wraps the line engine with one admitted
read snapshot per terminal and a 256-byte transfer bound. Completion uses a
service-issued monotonic ID and a private token count, never a client-supplied
consume count. Explicit failed-delivery acknowledgments preserve input;
duplicate/stale or wrong-connection acknowledgments fail. Connection identity is
supplied by trusted transport enrollment, never a request field. Withdrawal
preserves an unexposed snapshot, but consumes an exposed, unacknowledged snapshot:
its outcome is uncertain and must not be replayed to a replacement connection. Input flush and flushing signal events invalidate outstanding delivery;
failed configuration and NOFLSH preserve it. Identity exhaustion refuses further
admission rather than wrapping. Transport bindings must independently distinguish
service incarnations: these local IDs are correlation, not authentication.

`make test-terminal-transactions` runs production code under ASan/UBSan and
compiles it with native userspace flags. The layer is not yet connected to IPC
or a supervised process. The adapter must serialize calls, authenticate connection
ownership, account for delivered snapshots during foreground/revocation barriers,
and handle output delivery separately. No direct-client authority or live service
cutover is implied by these isolated tests.

## Approved direct-access decision

The user selected kernel-managed, process-bound terminal mappings, coordinated
revocation on foreground changes, and fresh enrollment after fork/exec. Cross-
process CLONE_VM uses kernel-mediated admission to the same userspace service.
Ordinary threads and ordinary MAP_SHARED IPC remain eligible; this restriction
is terminal-specific, not a global IPC restriction. Both owners of a shared
address space are ineligible until exclusivity is restored and enrollment repeats.

## Process-bound VM implementation (integration in progress)

`RegionKind::terminal` uses adapter-owned backing and dedicated reserve, activate,
retire and revoke operations. Regions are NX, optionally read-only, omitted from
COW children, and unavailable to ordinary user-copy, futex, mprotect and munmap.
The trusted adapter owns both live and inert backing through the relevant TLB
shootdowns. The VM primitive does not itself authorize foreground membership.

Activation and `share_process_space` use the same address-space topology lock.
A live-terminal count makes the sharing guard constant-time. A second process
owner cannot publish while live terminal mappings remain, and activation cannot
succeed with multiple owners. Ordinary threads do not increment this owner count.
The current clone caller fails closed with EAGAIN if the coordinator has not yet
retired a live enrollment. No live terminal enrollments are published today, so
existing cross-process CLONE_VM behavior is unchanged. The forthcoming coordinator
must retire them before this guard rather than exposing that transient to libc.

Retirement replaces present PTEs with preallocated inert backing, preserving
permissions, then completes a TLB shootdown before returning. This avoids a missing
mapping window for a racing client. The adapter must first close service admission,
drain publications and initialize permanently closed response/control state.
Neither old nor inert backing may receive subsequent service replies. Stale writes
to an inert request ring confer no authority. A retired mapping cannot reactivate;
a new enrollment uses fresh authority and backing. Reclaim only after client
quiescence or address-space teardown; bound retained mappings and fall back to
syscall admission when those credits are unavailable. These are coordinator
requirements, not guarantees provided by the VM helper alone.

Bootstrap VM self-tests exercise wrong owner/kind, NX/read-only protection,
ordinary-copy/futex/remap refusals, fork omission, sharing/activation exclusion,
inert replacement and final revocation. These use private inactive address spaces;
they are not evidence of live concurrent userspace revocation. Service transport,
foreground barriers, libc enrollment and interactive job-control qualification
remain outstanding. The normal terminal still uses the transitional kernel
backend until the userspace service and its lifecycle adapter are ready together.

Validation is retained in BUILD_DIR/terminal-mapping-results.json and its logs:
native userspace/VM boot, sanitizer transaction/discipline checks, required MWAITX,
AUTO, masked fallback, UEFI controlled-service launch, AMD userspace DMA/IRQ and
the production service demo pass. MWAITX and AUTO recorded real hardware attempts
with zero PAUSE fallback; the masked profile recorded no hardware attempts. These
are functional regression results, not terminal-service or performance evidence.
