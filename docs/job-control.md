# Job control and the userspace terminal service

Tunix runs a signed userspace terminal service for the physical console and
[pseudo-terminals](pty.md).
The kernel owns sessions, process groups, foreground authority, VFS endpoints,
keyboard IRQs and display sinks. The [input service](usb.md) interprets USB HID reports. The terminal service owns canonical editing, echo,
byte transformations, termios state and signal-character recognition. The previous
kernel line discipline has been removed. Kernel logs and the controlled init and
terminal roles' diagnostic output remain independent of the service.

## Supported behavior

1. Sessions, setsid/getsid, transactional setpgid and same-session SIGCONT permission.
2. Controlling-terminal acquisition, O_NOCTTY, /dev/tty, foreground queries/handoff,
   session-leader hangup and identity pins that prevent foreground PID reuse.
3. Bounded userspace canonical/noncanonical line processing and read transactions.
4. Signed-role launch, kernel-mediated request transport, keyboard/display bridging,
   readiness, service retirement, explicit restart after reclamation, and hangup.
5. SIGTTIN/SIGTTOU data/control admission, ISIG/NOFLSH/TOSTOP, orphan transitions,
   and stopped-process reporting after all live threads reach the userspace gate.
6. Native BusyBox and disk-zsh job control, including PS/2
   Ctrl-C/Ctrl-Z, jobs/bg/fg, pipelines and shell/job terminal-mode restoration.
7. Direct shared read/write transport with transparent libc dispatch, process-bound
   enrollment, descriptor/foreground/exec retirement and mediated fallback.

Disk roots containing zsh select it as the interactive shell; the embedded
boot/recovery image retains BusyBox. Bash remains an explicit build profile.
PTYs provide independent byte-stream terminals; additional serial termios modes
remain future work. See [direct terminal I/O](terminal-direct.md)
for protocol bounds, read expiry and uncertainty, lifetime hooks and qualification.

Fork children inherit permanently closed terminal mappings at the same virtual
addresses. This keeps libc cache pointers safe even after a raw fork syscall;
children must enroll afresh. The closed pages contain no parent data or service
authority, retain their read/write protections and are owned by the child's VM.
Further forks receive fresh zeroed pages rather than copies of client-written
closed storage. No general process-state page is introduced.

## Authority and locking

The identity registry owns session/group references and terminal foreground pins.
The short relationship lock serializes ownership and membership publication.
Allocate before taking it; signal delivery and object destruction happen afterward.
An affected-group cache tracks orphan status at publication, membership, session,
exit and reparent transitions. A mutation visits each affected group once, never
scans the global process registry. Terminal admission reads the cached result.
A non-orphaned-to-orphaned transition with stopped members queues retained group
references for HUP then CONT outside the lock. Default terminal stop signals are
ignored in orphaned groups; SIGSTOP remains unconditional.

A sleepable terminal authority gate serializes foreground/owner changes against
admitted kernel-mediated data transactions. Readers release their shared lease
before waiting for input. Authority epochs wake sleeping readers to recheck access.
Session-leader exit detaches ownership before resuming jobs, flushes service state,
and marks the old session hung up. Reads/writes from that session then fail EIO;
poll reports HUP. A fresh session can acquire the terminal independently.

| Background terminal operation | Signal | If blocked or ignored | Orphaned group |
| --- | --- | --- | --- |
| Read | `SIGTTIN` | Fail with `EIO`. | Fail with `EIO`. |
| Write with TOSTOP, or modify terminal controls | `SIGTTOU` | Permit the operation. | Fail with `EIO` if the signal is unsuppressed. |
| Poll | None | Sample readiness. | No job-control signal. |

After a default stop, continuation retries the interrupted terminal syscall.
Caught handlers follow the ordinary `EINTR` and `SA_RESTART` rules.

The native termios ABI now has twelve control-character slots, including VINTR,
VQUIT and VSUSP. Native applications must be rebuilt; this is not a Linux ABI.
Timed reads and additional VMIN values remain future work. PTYs share this
userspace engine; their allocation, readiness and lifetime contracts are in [pty.md](pty.md).

## Service transport and lifetime

`Role::terminal` is a singleton software role launched only by compiled init policy,
with UID/GID 3, no device grants and no delegated launch/publication rules. It starts
in its own session and never acquires a controlling terminal. The kernel verifies
its embedded image and signed record. Executing `/sbin/terminal-srv` ordinarily
does not grant a role. The private service operation authenticates the live role
and registered owner, never a supplied PID. Signal requests can target only the
current terminal foreground group, and only INT, QUIT or TSTP.

`kernel/tty/service.cpp` queues copied requests in per-owner FIFOs and indexes
them by a monotonic correlation ID. The caller's kernel frame retains each
request until reply or retirement. Keyboard data arrives from `input-srv`
through the shared input ring. Completion waits hold no descriptor,
file-position, relationship or broker lock. The broker lock can query the role
ledger; role revocation drops the ledger lock before closing the broker. No user
copy, display output or signal posting occurs while the broker lock is held.

A request has a five-second deadline. An unresponsive service closes admission and
wakes retained callers; uncertain requests are not replayed. Role loss on exec/exit
closes the binding before reclamation. Ordinary callers receive EIO/HUP while the
service is absent; there is no ordinary-output bypass to a second line discipline.
Init reports worker death without automatically restarting it. Tests explicitly
kill, collect and restart after the singleton ledger charge is reclaimed.

The console owner serializes its production `Discipline` and `Transactions` engines;
two additional logical owners handle [PTYs](pty.md) with independent line state.
They have a 4096-token input queue and canonical line limit, an independent
256-byte protocol transfer size, and an 8192-byte output queue. Output drains before completion, so TCSADRAIN has no
outstanding service transmit queue. Configuration/flush replies publish readiness.
The kernel copies read results before acknowledging delivery. Failed copyout
preserves input; duplicate/stale/wrong-connection acknowledgments cannot consume it.
An already copied result is not replayed if its completion races flush or failure.

For direct clients, the transaction ledger distinguishes an unexposed
snapshot from an exposed response. Withdrawal preserves unexposed input but
consumes an exposed unacknowledged snapshot: its outcome is uncertain. The adapter
must supply authenticated connection identity, mark exposure before publication,
and drain publications before withdrawal. Local IDs alone are not authority.

## Process-bound mapping foundation

`RegionKind::service` uses adapter-owned NX backing and dedicated reserve,
activate, retire and revoke operations. Ordinary copy/futex/mprotect/munmap cannot
mutate or transfer it. Activation and `share_process_space` share the VM topology
lock; a live mapping count makes the sharing guard constant-time. Another process
owner cannot publish while live mappings remain, and activation requires exactly
one process owner. Ordinary threads do not increment that count.

Retirement replaces present PTEs with prepared inert backing, preserves access
permissions, and completes a TLB shootdown before returning. `prepare_service_mapping_close`
allocates VM-owned zeroed pages before exposing the connection; `close_service_mapping`
consumes that prepared backing without allocation and transfers its lifetime to
VM teardown. Failed preparation leaves the mapping unchanged. The lower-level
`retire_service_mapping` variant retains adapter ownership of explicitly supplied inert
backing. Close admission before requesting service detach.

Confirmed detach
permits alias reuse; uncertain detach replaces service aliases with inert backing
too, so delayed stores cannot reach a new connection. Keep exposed client mappings
inert until VM teardown; bound retained credits and use the syscall path when they
are exhausted.
No retired binding may reactivate. The VM helper alone does not authorize a
foreground process or establish descriptor authority.

Cross-process CLONE_VM/CLONE_FILES retire direct access before publishing another
owner; both processes use mediated admission until exclusivity and fresh enrollment.
Ordinary MAP_SHARED IPC and same-process threads remain eligible. Close, replacement,
rights attenuation and shared-description flag changes withdraw affected endpoints.
Foreground/owner changes withdraw that terminal's slave cohort before authority
changes; PTY masters keep their independent descriptor authority. Fork creates
closed mappings; committed exec and process exit retire old connections. Descriptor
transfer grants no authority over the sender's mappings.

Transparent libc dispatch uses the recoverable-copy helper in [checked-copy.md](checked-copy.md).
It preserves ordinary memcpy and application signal handlers. Successful copying
alone does not prove live authority: libc also checks the protected control and
response sequence. Reentrant/contending calls and ineligible processes use the
mediated route to the same service.

## Validation

`make test-terminal-discipline test-terminal-transactions` runs production engines
under ASan/UBSan and compiles them with native flags. `make test-userspace` checks
session/group lifetimes, control and background I/O, orphan HUP/CONT, all-thread
stops, unsigned-role refusal, singleton admission, blocked-reader service death,
hangup and explicit restart. Bootstrap VM tests cover mapping ownership, permission
refusal, closed fork inheritance, sharing exclusion, inert replacement and revocation in
private inactive address spaces. The native suite additionally exercises live
direct retirement, raw fork, threads, descriptor races and bounded fallback.

`make test-keyboard` and `test-keyboard-uefi` exercise real PS/2 input and rendered
output. `make test-busybox` uses a disposable disk root and drives the interactive
ash job-control cases through QMP key injection. The maintained BusyBox fork has
a TUNIX_NATIVE-only per-job termios preservation change; normal upstream behavior
is unchanged. The host runner accepts Tunix's signal-name job statuses (TSTP/TTIN)
as well as the word Stopped.

Run required MWAITX, AUTO and masked service-execution checks sequentially, plus
BIOS/UEFI, production, Bash and device regressions. Preserve logs under BUILD_DIR.
These are functional emulator results, not hardware performance measurements.
Earlier checkpoints are retained in terminal-control-results.json and
terminal-mapping-results.json. `build/terminal-service-results.json` records the
current mediated-service matrix with log hashes and retained failed attempts.
Native and UEFI suites cover closed fork inheritance and owned retirement; required
MWAITX, AUTO and masked profiles pass, with hardware attempts and zero PAUSE in
the required hardware profile. BusyBox jobs/pipelines/mode restoration, production
service demo, Bash, UEFI keyboard rendering and AMD DMA/IRQ regressions also pass.
The subsequent direct integration matrix is recorded in
`build/terminal-direct-results.json`; see [direct terminal I/O](terminal-direct.md) for its adversarial
read/write and lifetime coverage. Device regressions account for init's persistent
terminal child and its pre-service stdout initialization. The runner rejects
unexpected panics without waiting for timeout.
