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
migration state, not a second intended production backend. Controlling-terminal
ownership, service launch/transport, direct-path enrollment, orphan/hangup rules
and interactive shell job control remain outstanding.

Validation for this checkpoint is retained in BUILD_DIR/job-control-results.json
and job-control-*.log: native userspace/session tests, sanitizer/native compilation
of the line engine, required MWAITX (actual hardware attempts, zero PAUSE), AUTO,
masked fallback, UEFI controlled-service launch, Bash/PS2 and production service
demo all passed. These are functional emulator checks, not performance evidence.
The UEFI runner initially exhausted GRUB memory at 128 MiB before kernel entry;
service tests now use SERVICE_TEST_MEMORY=512M by default and the retry passed.
