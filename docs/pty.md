# Pseudo-terminals {#native_ptys}

Tunix provides Unix98-style `/dev/ptmx` masters and `/dev/pts/N` slaves. Both
ends use the signed `terminal-srv`; the kernel owns descriptors, session and
foreground authority, mappings, readiness and endpoint lifetime. Line editing,
echo, signal-character recognition and byte queues remain in userspace. PTY
output is a byte stream, never input to the physical console's screen parser.

Run `ptyrun` for an interactive shell, or `ptyrun program arguments...`. This
small terminal emulator bridges the physical console to a PTY, preserving
backpressure and restoring the console's modes and descriptor flags on exit.
The embedded BusyBox and disk shells can run inside it; ordinary applications
continue to use read/write, termios, poll/select and job-control APIs.

## Application API

`posix_openpt(O_RDWR | O_NOCTTY)` allocates a locked pair. `grantpt` assigns the
slave to the caller's real UID/GID with mode 0600; `unlockpt` permits slave opens.
`ptsname` and the bounded `ptsname_r` return `/dev/pts/N`. The latter returns an
error number, preserves errno and leaves the output unchanged on failure.
The slave supports ordinary VFS ownership/mode changes; device access still
honors the caller's namespace attachment restrictions.

`<pty.h>` and `<libutil.h>` expose `openpty`, `login_tty` and `forkpty` in libc;
no separate libutil is required. `openpty` publishes its output descriptors only
after all requested configuration succeeds. Its optional BSD-style name argument
has no length; callers should instead use `ptsname_r`. Returned descriptors are
not CLOEXEC. `forkpty` gives the child a new session, controlling slave and
standard descriptors; the parent receives its master. `login_tty` can leave
session/descriptor changes in place if a later operation fails.

`openpty` derives the slave directly from its master with `TU_PTY_OPEN_PEER`.
It performs no ambient pathname lookup. This and `TU_PTY_GRANT`/`TU_PTY_LOCK`
require both `TU_RIGHT_IOCTL` and `TU_RIGHT_PTY_PEER`; derived descriptor rights
cannot exceed the master's admitted rights. `TU_PTY_INFO` is an observational
versioned query. An attenuated master cannot recover derivation authority.
An already delegated master can derive its peer in capability mode, whereas a
new ambient `/dev/ptmx` open remains forbidden there.

Each pair has independent termios, window size, controlling session and foreground
group. `/dev/tty` resolves the caller's controlling endpoint without reconnecting
through a pathname. `ttyname_r` returns a slave name only when that exact inode
is visible in the caller's namespace. A master cannot become a controlling TTY;
it can observe the slave's foreground group/session without belonging to it.
Slave job-control checks and signal delivery use the existing kernel relationship
machinery. Changed `TIOCSWINSZ` metadata sends SIGWINCH to that pair's foreground
group; zero rows/columns are valid. The physical display remains fixed at 80x25.

## Workers, shared I/O and readiness

Two migratable logical PTY owners run alongside the physical console owner in
`terminal-srv`. There is no per-pair process, thread or CPU affinity. Endpoints
and clients are owner-confined. Each turn rotates endpoints and clients, admitting
at most 64 direct requests, with at most eight from one endpoint, before checking
copied controls. Notifications target only the owning lane. Without shared clients,
owners park indefinitely on copied requests; active bindings retain bounded
expiry checks. Allocation belongs to CREATE/ATTACH, not steady-state I/O.

Eligible master and foreground slave operations use common process-bound shared
terminal bindings through transparent libc dispatch. Kernel-derived pair/side
metadata belongs to the trusted attachment, not a client-writable request.
CLONE_VM/shared descriptor-table cases retain mediated fallback. Fork inherits
closed mappings; children enroll afresh. Foreground transitions withdraw only
slave bindings for the affected terminal; masters retain independent descriptor
authority. Last-slave close preserves master offers so accepted tail output
drains before mediated EIO. READ/ACK offers preserve failed copyout;
uncertain exposed deliveries expire without replaying bytes to another reader.

A provider-wide status plane publishes readiness and termios control flags. Its
kernel-written identity/waiter plane is read-only to the service. Status is
observation, never authority. Direct operations publish state before their
completion; a kernel notification is needed only for active pollers/mediated
waiters. The publisher and waiter enrollment use full store/load ordering to
prevent missed wakes. Kernel notification handling must not deduplicate against
an older private sample: intervening silent transitions make that sample stale.

## Lifetime, names and quotas

Names and terminal identities never recycle during a boot. `/dev/pts` initially
has one shared boot-devfs backing: namespace clones retain their own attachment
policies while seeing the same pairs. Independent devpts instances are not yet
exposed. Descriptor-relative peer opening retains the original attachment and
its restrictions; it never reconnects a foreign descriptor to a replacement view.

Final master-description close immediately closes shared admission and wakes
waiters. Prepaid, sleepable retirement withdraws mappings, sends SIGHUP/SIGCONT to
the foreground group, unlinks the slave and retires its service context. Duplicates,
fork aliases and queued SCM_RIGHTS owners keep the same description alive.
Transfer preserves rights and original attachments; peek creates a separate
receiver owner, failed copyout preserves the queued owner, and unread ancillary
disposal releases it. Close hooks do not allocate or wait for a worker. Kernel
instances, nodes, files, controlling-session associations
and provider planes have explicit pins; the retirement worker breaks the pair's
construction pin on its inode. Retained old files never become a new pair.

Master reads initially return EAGAIN without input. After the last slave closes,
accepted output drains before EIO; the slave can reopen while the master remains
alive. Master writes can still queue input during that interval. Master close
makes slave reads EOF and writes EIO. Provider loss hangs up every old pair;
a restarted `terminal-srv` cannot retarget retained descriptors or mappings.

Limits are 256 retained pairs system-wide, 64 per creator UID and 2048 live
terminal bindings. Descriptor admission separately uses RLIMIT_NOFILE. Pair quotas include retained, unlinked
objects, including uncertain live-provider retirement quarantines. Binding storage
grows in stable chunks of 32. Protected service mappings
share an address-space budget of 8192 regions and 64 MiB, including closed and
fork-inert aliases. Both budgets survive until exec/exit; exhaustion preserves
mediated I/O. Provider status uses two 16-KiB mappings per incarnation. These
budgets are distinct from FD rights, pair quotas and service-role authority.

Line processing shares the console's bounded engine: 256-byte canonical lines,
4096 input tokens and 8192 output bytes, with bounded master-side buffering.
Noncanonical VMIN supports 0/1 and VTIME is zero; other values fail truthfully.
As with other direct services, a declined libc enrollment can remain negatively
cached until an ordinary FD/terminal-control cache reset; mediated I/O remains
correct, and explicit native enrollment is available.
Packet mode, serial flow control, independent devpts instance creation, full
serial termios and login-accounting databases are not implemented.
[Vim's native port](vim-port.md) enables `:terminal` and job/channel APIs. Zsh's
optional PTY module still requires separate port-profile work.

Idle PTY owners arm each open direct client and rescan its request sequence
before parking. A libc client that sees an armed owner uses the existing
binding wait to latch a wake on its lane. Copied requests also wake their lane.
The nearest exposed read lease sets the absolute wake deadline. A client
using the original polling protocol keeps the one-millisecond fallback on its
lane. Owners and queues remain scheduler-managed.

## Validation

- `make test-pty-status`: production publication helper under ASan/UBSan,
  including 100000 concurrent waiter/publication handshakes.
- `make -j32 test-pty USER_TEST_CPU_PM=1`: native BIOS suite, including PTYs,
  existing terminal/job-control regressions, namespaces, rights and VM lifetimes.
- `make -j32 test-pty-uefi USER_TEST_CPU_PM=1`: equivalent native UEFI coverage.
- `make -j32 test-busybox`: real PS/2 input through `ptyrun sh`, nested ash jobs,
  Ctrl-Z/fg/Ctrl-C, canonical input and physical-console restoration on ext2.

The native PTY tests cover binary data, backpressure, copyout cancellation,
slave reopen, dup/queued-transfer close semantics, resize/signals, foreground handoff, provider
restart, confinement and shared namespace backing. Forty-eight live masters
verify growth beyond the former binding/mapping limits and assert actual shared
completions. Run required/AUTO/masked service profiles after mapping or wait changes.
Functional KVM results do not constitute physical-hardware performance evidence.

The 2026-11-13 Ryzen 9950X/KVM qualification passed native BIOS and UEFI tests,
required MWAITX/AUTO/masked service profiles, full kernel/userspace LTO under UEFI,
nested BusyBox job control on ext2, the stream fixture and all eight BIOS/UEFI,
AMD/Intel, one/two-IOMMU-engine NIC configurations. The full host suite passed;
Doxygen generated without warnings. USB shell fixtures passed with both virtual
IOMMU vendors. Physical PTY validation on the N100 remains unqualified.
