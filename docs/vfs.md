# VFS, device nodes, and keyboard input

Tunix now has a kernel VFS with a small immutable in-memory root, a devfs mount,
and a kernel PS/2 driver feeding a terminal. It is a POSIX-oriented subset;
normal boot still uses the embedded root and requires no changes to raw-sector
GRUB boot. `make run` still uses host CPU features and KVM.

UEFI uses the same terminal through an RGB framebuffer: run `make run-uefi`,
or `make test-keyboard-uefi QEMU_CPUS=2` for PS/2 and rendered-pixel validation.

## Try typing

Run `make run BASH=0`, focus QEMU's graphical guest window, and wait for
`keytest: ready>`. Type a line and press Enter. The program reads stdin using
`read()` and prints `keytest: received: ...` to stdout, visible on the boot display and serial.
Backspace erases the last character; Ctrl-U discards the unfinished line.
Ctrl-D submits an unfinished line without a newline, or returns EOF when the
line is empty. In this profile, init launches `/bin/keytest` and remains the orphan reaper.
After Ctrl-D ends the program, init stays alive; it does not respawn the demo.

The first keyboard layout is US ASCII. Shift, Caps Lock, Ctrl, repeat,
press/release, keypad Enter/slash, and extended-prefix handling are supported.
Arrow/function keys have no editing action. Caps Lock state is software-only;
physical keyboard LED updates, USB/HID, mouse support, and layout selection
remain future work. Serial output is a debug mirror; typing in the host serial
terminal is not guest keyboard input. For a headless VM, use QMP key injection
or the automated keyboard test.

## Namespace and backends

The trusted scoped traversal API uses a demand-allocated MountTopology,
with exact view+dentry mountpoint lookup, owning results and namespace-root
bounded `..`. Scoped getcwd rejects detached/foreign locations rather than
inventing a path. Process syscalls now select these helpers through their filesystem context.
Legacy topology remains for boot construction and kernel fixtures. Shared dentry
cover counts protect mountpoints even when published in a different view.
The trusted MountNamespace owner supplies reference lifetime and a local topology
lock.

Its clone operation pins a source snapshot, prepares new attachments and
revalidates before commit, remapping root/cwd by identity while retaining shared
filesystem backing. Namespace and view allocations charge metadata bytes until
final release, including detached views. Shared/private/slave/shared-slave
propagation uses prepared, atomic
multi-namespace transactions. Propagation controls remain trusted APIs. Native descriptor-backed namespace
cloning/entry is implemented; scoped mount-management and signed provider
publication remain the next integration stage. See [the implementation plan](mount-namespaces.md)
for locking, rollback and the remaining migration.

Each userspace Process owns a separately reference-counted filesystem context.
Its root/cwd paths and umask are snapshotted together on fork; native threads
share the context and exec retains it. Cwd replacement drops displaced owning
paths after the context lock is released. File, named-memory and message-queue
creation read umask from this context, independently of credential locking.

The owning namespace selects absolute lookup, executable interpreters and
directory enumeration; normal boot imports its selected root/devfs/recovery
and storage attachments before starting processes. See [the namespace plan](mount-namespaces.md) for pending
scoped mount authority and provider publication. Process-wide namespace switches
require one actual task; native inspect/copy/join handles attenuate independently. Relative directory-FD
lookup follows the original published attachment tree; absolute lookup uses the
selected namespace. Detached roots remain disconnected from replacements.

### Embedded root and directory backends

The embedded root contains `/bin/init`, `/bin/child`, `/bin/keytest`, and
`/bin/service-demo` as
read-only executable regular files. The default installs `/bin/busybox` and its reviewed aliases sharing one inode.
The optional `BASH=1` profile adds `/bin/bash` with the same immutable
0555 executable contract and selects it for init's terminal launch. The Bash profile
is documented in [bash-port.md](bash-port.md); `make run BASH=1` launches it. /lib contains ld-tunix.so and libtest.so;
these permanent immutable payloads support the initial dynamic loader without a
disk filesystem. Devfs covers `/dev` and publishes:

| Path | Operations |
| --- | --- |
| `/dev/console` | Bootstrap terminal input and display/serial output |
| `/dev/tty0` | Same terminal state; eligible session-leader opens acquire unless O_NOCTTY |
| `/dev/tty` | Caller's controlling-terminal alias; ENXIO without ownership |
| `/dev/null` | Read EOF, discard writes |
| `/dev/zero` | Read zeros, discard writes |
| `/dev/diskN`, `/dev/diskNpM` | Disk and volume metadata. Raw data needs a [storage grant](storage-capabilities.md). |
| `/dev/pci/`, `/dev/usb/`, `/dev/input/` | Live hardware metadata. |
| `/dev/by-id/`, `/dev/by-name/`, `/dev/disk/by-uuid/`, `/dev/disk/by-partuuid/` | Identity endpoints and relative aliases from [device policy](device-management.md). |

Directory entries, filesystem nodes, mounts, open-file descriptions, and
per-process descriptor tables are separate objects. Pathname traversal handles
absolute/relative names, repeated slashes, `.`, `..`, trailing slashes, and mount
crossing. `..` at the devfs root returns to `/`; `..` at `/` stays there.

The root and devfs are initialized before init. Bootstrap nodes have boot-long
owners. Lookup constructs dynamic device entries from an immutable policy
generation and checks the live ID. Owning paths protect lookup results, open
files and cwd. Reclamation callbacks release dynamic entries at last reference.
See [VFS foundations](vfs-foundations.md).

Bootstrap lookup scans a small static table. Device names use a sorted index
and enumeration resumes by device ID across policy generations. Scoped walks briefly pin the selected and original-FD namespaces under global
admission, then retain ordered local topology and backing ancestry leases. They
hold no global lock across backend lookup/I/O. Rename takes the backing writer;
managed directories also retain individual mutation locks.

The managed backend
indexes names and directory cookies with one pair of links per entry. Entries
grow on demand; enumeration resumes at the first live cookie at or above the
requested offset. Enumeration returns copied records and releases namespace locks
before user copyout.

`Filesystem` lookup/enumeration operations and
file `Operations` are separate backend interfaces. A bootstrap device registry
associates names and major/minor identifiers with character-device operations.

Future userspace device adapters need IPC, authenticated service handles,
cancellation and server-death handling. Filesystems and the page cache remain
kernel-owned under the [hybrid architecture](userspace-kernelspace-split.md). The interfaces can block and
return errors, and no descriptor-table spinlock spans a backend call. They do
not implement general remote filesystem/device adapters; the terminal uses its
own authenticated userspace broker.

Trusted kernel APIs now provide bounded
mutable namespaces, directory revisions, link/unlink/rename and mount publication.
Applications cannot create, remove or rename entries in the embedded root or devfs.

### Descriptor paths and named FIFOs

The synthetic
`/dev/fd` directory enumerates the caller's open descriptors. High-numbered
aliases allocate a name only while a lookup retains it. Enumeration generates
the same synthetic inode and name directly without allocating an alias.

Ext4 and ext2 support persistent FIFO names and transient pipe buffers. Their access and lifetime
rules are described in [IPC](ipc.md).

Exec obtains an owning immutable `vfs::Image` after VFS permission checks.
Embedded spans remain permanent; ext2 and ext4 snapshots retain source/media ownership
through lazy VM and fork lifetimes. See [disk execution](disk-exec.md) for the
image callback, reclaimer, quotas and native copied-snapshot and leased-source dependency opens.

[FAT32](fat32.md), [ext2](ext2.md) and [ext4](ext4.md) share kernel file caching and [block I/O](storage.md). Embedded files read directly from permanent bytes. See [writable filesystems](writable-filesystems.md) for mutation, permissions and synchronization, and [mount administration](mount-filesystems.md) for the native userspace commands and namespace authority.

Immutable nodes are root-owned
with fixed modes; process credentials now enforce search/open/execute permissions.
Console/tty nodes are 0600, while null/zero are 0666. Persistent roots provide [local account databases](multi-user.md). Ext2 enforces mutable ownership and modes. Major/minor device IDs use `(major << 32) | minor` in tunix's
own ABI. Immutable embedded files report zero timestamps; disk backends supply
their persisted timestamps.

## File and process semantics

Regular files support process-owned advisory byte-range locks via
`fcntl(F_GETLK/F_SETLK/F_SETLKW)`. These locks identify the VFS inode and
process incarnation. Hardlink aliases share the same lock state. A conflicting
nonblocking request returns EAGAIN. Blocked requests park interruptibly, and
detected wait cycles return EDEADLK. Ranges support SEEK_SET/CUR/END, backwards
lengths and zero-length locks through future EOF. Access mode and the descriptor's
LOCK right govern acquisition.

| Descriptor or process event | Effect on process-owned range locks |
| --- | --- |
| Close any FD for the inode | Release that process's locks on that inode. This includes `dup2` replacement and close-on-exec. |
| Fork | The child does not inherit the parent's locks. |
| Close a slot in an independently shared `CLONE_FILES` table | Release the locks associated with that table for the inode. |
| Exec | Descriptors retained across exec preserve their locks, subject to the close rule above. |
| Exit | Release the process's locks regardless of descriptor-table sharing. |

Ranges and contended-inode wait channels allocate on demand. Each
descriptor table tracks its own ranges for exec and exit, and waiting requests
keep their records on the calling task's stack. Deadlock checks follow a bounded
chain of selected blockers, as Linux does. A range split prepares spare
records before committing the edit.
[Linux POSIX record locks](https://github.com/torvalds/linux/blob/v6.12/fs/locks.c)
Range lookup follows the inode's own range list.

Only contended inodes occupy
a wait channel. Updates publish a per-inode sequence before notifying waiters
outside descriptor and registry locks. A shared owner graph still detects
cycles spanning different inodes. Exhaustion returns ENOLCK. Ordinary I/O
continues under advisory locking.

Libc supplies open/openat, read/write, close, dup/dup2, fcntl, stat/fstat/fstatat,
lseek, chdir/fchdir/getcwd and opendir/readdir/rewinddir/closedir/dirfd.

Directory streams buffer fixed-size `getdents` records in an anonymous mapping.
The VFS resolves mount covers in the descriptor's namespace, then releases the
topology lease before copying a batch. A partial read advances the shared offset
only past complete records. If the first copy faults, it returns `EFAULT` without
moving the offset. Direct `read` on a directory returns `EISDIR`. Seeking
supports rewind to zero only.

Each successful open creates a new reference-counted open-file description.
Dup and fork share its offset and status flags. Each descriptor owns CLOEXEC
independently. CLONE_FILES shares a descriptor table; exec unshares it before
closing CLOEXEC entries. Cwd is independently inherited and retained across
exec; CLONE_FS is not implemented. Init starts with descriptors 0, 1 and 2
opened on `/dev/console` with read, write and write access respectively.

Operation lookup takes an owning file reference under a short table spinlock;
close detaches the slot and performs final release after unlocking. An operation
already in progress can finish through its pin after another thread closes the
slot. Shared regular-file offsets and directory cookies have per-description
reservations. A short mutex claims/releases the reservation; backend I/O and
checked user copies run with that mutex released. Contenders wait interruptibly
on the reservation queue, preventing an exec/exit dependency on an
uninterruptible sibling. Every successful reservation commits or releases on
all return paths. Directory callbacks receive the File so backends can retain
per-open cursors; a failed copy leaves the public cookie unchanged.
Terminal input waits own neither the file-position mutex nor the terminal-state
mutex. Streams have no per-open input queue: competing readers consume the same
terminal input, rather than receiving duplicate keystrokes.

Checked transfer adapters keep raw user pointers out of backends. A failed
terminal copy leaves its staged input available; failed directory copying does
not advance that entry's cookie. Character devices reject lseek with ESPIPE.
Creation/truncation on immutable mounts fails with EROFS. Pathnames (including
exec) are limited to 4095 bytes and components to 255 bytes.
Tunix's fixed-width stat, dirent and termios layouts are not Linux binary ABI.
Filesystem ABI v2 expands the fixed directory record; rebuild native applications.

## Descriptor tables

The first 32 entries live inline. Sparse overflow leaves allocate only the
needed descriptor ranges, with bitmaps for finding the lowest free slot and
iterating live entries. Table memory grows with touched ranges and is recycled
when the last table owner releases it. Fork snapshots live entries and excludes
unpublished reservations. Internal descriptor transactions size their reservation
storage to the requested batch, subject to the destination FD limit. Small
transactions use inline storage. Reserve and copyout precede publication, and
cancel returns all reserved slots. Exec retires close-on-exec entries in bounded
batches.

Initial soft and hard `RLIMIT_NOFILE` values are both 1,024. An administrator can
raise the hard limit up to `fs.nr_open`, which defaults to 1,048,576. Lowering a
process limit preserves already-open descriptors. Changes to `fs.nr_open`
govern subsequent hard-limit requests. The `fd_set` ABI still covers 1,024
numbers. Use `poll` or persistent readiness to monitor higher numbers.

Both modes of `close_range(first, last, flags)` walk occupied slots in the
inclusive range. `UINT32_MAX` reaches the end of the table, including any
existing FDs above a lowered soft limit. No other flags are accepted.

| Flags | Effect | Example |
| --- | --- | --- |
| `0` | Close live FDs. Retirement can sleep between closes. | Init and login children keep only selected endpoints. |
| `CLOSE_RANGE_CLOEXEC` | Mark each FD for close on exec. Existing bindings and watches stay live until then. | D-Bus launchers mark inherited FDs and exempt the address pipe. |

A shared descriptor table can change between batches. Launchers needing a
consistent private result should use a separate table in the child.

`test-userspace` exercises 4,096 dense aliases alongside a sparse descriptor at
1,048,575. It checks lowest-slot reuse, high-numbered polling and readiness
retirement, fork snapshots, spawn file actions, close-on-exec and range close.

## Descriptor authority

Native `<tunix/capability.h>` provides `tunix_fd_rights_get(fd, &mask)` and
`tunix_fd_rights_limit(fd, mask)`. A new descriptor starts with `TU_RIGHT_ALL`;
ordinary open access mode still applies independently. Limiting may only remove
bits, with EPERM for an attempted increase and EINVAL for unknown bits. A missing
right produces EPERM before backend invocation. Invalid descriptors return EBADF
and failed query copyout returns EFAULT. These APIs use the normal libc -1/errno
convention. Rights are fixed-width 64-bit masks in the native ABI.

Read, write, seek, stat, ioctl, relative directory lookup, fchdir, directory reads
and F_SETFL have separate rights. Querying rights/status flags, setting CLOEXEC,
closing and duplicating remain permitted even with a zero mask. Dup/dup2/F_DUPFD
copy current rights; fork snapshots them, CLONE_FILES shares them, and exec
preserves surviving entries while unsharing its table before CLOEXEC cleanup.
Existing duplicates retain their own masks. Open-file descriptions still share
positions and status flags. In particular a duplicate retaining SETFL can change
the shared status flags even if another duplicate has lost that right.

Rights are checked together with acquisition of an owning operation pin under
the table lock. Restrictions and close do not revoke operations already admitted.
No slot reference survives unlocking. Growth prepares missing segments outside
the lock and publishes them after rechecking capacity. Existing slots never move;
a racing grower discards unused preparation after unlocking. Partial allocation
failure leaves publication and references unchanged. The ceiling is 1024; no bitmap shift depends on
FD width. Descriptor flags now live with each entry.

Without explicit capability mode, global paths remain accessible and LOOKUP
permits normal relative lookup including `..`. In capability mode only explicit
directory-relative openat/fstatat are admitted, with absolute and parent traversal
rejected. Successful opens start with normal descriptor rights, subject to the
caller's credentials. [The IPC contract](ipc.md) records bounded descriptor
transfer, current transport quotas and restrictions on transferable object graphs.
Command-specific ioctl allowlists and broader resource delegation remain future work.

## Terminal behavior

A signed userspace service owns line processing; the kernel retains VFS endpoints,
foreground authority and PS/2/display hardware. The terminal supports ICANON,
ECHO, ECHOE, ECHOK, ECHONL, ICRNL, OPOST/ONLCR, ISIG, NOFLSH and TOSTOP.
VINTR, VQUIT and VSUSP request kernel-scoped signals to the foreground group.
VERASE, VKILL, VEOF and optional VEOL select canonical editing/boundaries.

Canonical reads wait for a completed line or EOF boundary and return at most
one such record, retaining the unread suffix for small buffers. EOF is a queue
boundary, not a stored byte or permanent hangup. Echoed tabs expand to eight
spaces with tracked erase width; raw input still contains the tab byte.

Noncanonical input supports VMIN=1/VTIME=0 (wait for at least one byte) and
VMIN=0/VTIME=0 (return available bytes immediately, or zero). O_NONBLOCK returns
EAGAIN when no queued input is available, including in VMIN=0 mode. Unsupported
termios flags, timers, baud controls and VMIN values fail with EINVAL rather
than pretending to work. Keyboard control NUL is preserved in noncanonical reads.

isatty, tcgetattr, tcsetattr and tcflush use terminal ioctls. Output is synchronous,
so TCSADRAIN has no asynchronous transmit queue to wait for. TCSAFLUSH also
flushes input. Changing canonical to noncanonical publishes an unfinished line;
other queued input is retained. Mode changes do not retroactively reinterpret
stored bytes. Terminal output applies newline processing before sending raw
bytes to the selected display and COM1; kernel logs retain their existing newline/color behavior.
Both VGA and RGB consoles support carriage return, line feed, backspace, tabs
and scrolling. Both displays use [service-controlled cursor shapes and blinking](terminal-screen.md).
NUL writes are
counted but do not render a glyph.

Terminal waits are interruptible. Signals produce EINTR or restart read with
SA_RESTART; a killed/exec-retired reader releases its file operation pin before
termination. Controlling-terminal ownership and foreground-control ioctls are implemented
([contracts](job-control.md)), including background read/write enforcement,
ISIG-generated signals, orphan transitions and all-thread stop reporting.
[Direct shared read/write transport](terminal-direct.md) is available through
transparent libc dispatch for eligible foreground processes, with mediated
fallback to the same service. [Pseudo-terminals](pty.md) use the same line
engine with independent byte queues and session authority. Timed noncanonical
reads remain unsupported.

## IRQ and worker contracts

The driver performs bounded controller/keyboard command polling, disables
controller translation, selects scan-code set 2, and configures IRQ1 using ACPI
interrupt overrides. Unsupported/missing hardware or initialization failure
leaves input unavailable without an unbounded boot wait. The unused auxiliary
port is disabled; a future mouse driver must coordinate shared controller access.

The hard handler drains available bytes into a preallocated 256-byte queue and
wakes a scheduler-managed kernel worker. The existing IRQ dispatcher owns LAPIC EOI. No user
code, allocation, decoding, logging, terminal echo or blocking occurs in the
hard handler. The worker decodes scan codes and publishes normalized reports
through the shared PS/2 and USB input inventory.

`input-srv` sends mapped
keystrokes to `terminal-srv` through their shared ring. The terminal service
performs editing, echo and line processing. Driver/route storage is kernel-owned and permanent; opening or
closing a terminal does not change hardware ownership. It stays separate from
the existing userspace PIT IRQ capability/API.

Queue overflow/parity errors reset decoder modifier/prefix state and discard the
unfinished terminal line. The terminal has a 4096-entry committed input queue
and a 4096-byte line buffer. Overflow drops
a whole newly completed line. Noncanonical overflow can discard bytes; there is
no public overflow-counter ioctl yet. These are bounded initial capacities, not unbounded buffering promises.

## Validation

```sh
make -j6 test                     # includes sanitized production scan-code decoder
make test-userspace              # includes VFS/descriptor/process tests
make test-keyboard               # actual PS/2 keys injected through QMP; host KVM
make test-keyboard USER_TEST_CPUS=16
```

The keyboard runner waits for the demo, sends real emulated make/break sequences,
and checks both serial output and the physical VGA text buffer. It exercises
Shift/Caps/Backspace, partial canonical reads, invalid buffers without losing
input, EOF boundaries including queued newline/EOF, kill-line editing,
noncanonical input without Enter, control NUL, VMIN=0, unsupported timers,
EINTR/SA_RESTART and blocked-reader termination. Temporary QMP/log/overlay files
are isolated and the QEMU child is always reaped.

Userspace VFS tests cover paths, mount crossing, stat types, regular contents,
shared/independent offsets, fork, CLONE_FILES/exec unsharing, CLOEXEC, cwd,
/dev/null and /dev/zero, directory enumeration and descriptor exhaustion.
Existing process, signal, SIMD/TLS and userspace IRQ tests remain required.
Production validation can run `tools/keyboard_test.py` directly against a
SELF_TESTS=0 image, omitting --require-vfs-tests. Existing kernel smoke alone
still does not establish userspace/keyboard coverage.

References: [POSIX open](https://pubs.opengroup.org/onlinepubs/9799919799/functions/open.html),
[terminal interface](https://pubs.opengroup.org/onlinepubs/9699919799/basedefs/V1_chap11.html),
[QEMU monitor key injection](https://www.qemu.org/docs/master/system/monitor.html),
[QEMU PS/2 implementation](https://github.com/qemu/qemu/blob/master/hw/input/ps2.c).

## IPC file descriptions

Anonymous transport files have no namespace node. Their backend supplies stat,
readiness, a subscription source and endpoint release. Generic file operations
must check for a null node before querying namespace properties. File pins keep
endpoint/source lifetime stable across checked copies and blocking operations.
Terminal readiness is published after input/termios updates. See [IPC](ipc.md) for
poll/select admission, authority and concurrent-close semantics.


SCM_RIGHTS snapshots owning descriptions plus per-FD rights under the table lock.
Receive reserves slots before copyout and publishes only after every required copy
succeeds. Immutable namespace files and audited shared-memory leaf objects are
transferable; anonymous endpoints/listeners/scopes are rejected to prevent cycles.
Named priority queues have independent open descriptions and retained object
references across unlink. Flag changes use an open-description mutex shared by
F_SETFL and mq_setattr, so an old-attributes copy and its update serialize without
holding a descriptor-table spinlock across faultable copies. Process retirement
releases its file table before publishing waitable exit status, even if internal
Process snapshots still retain metadata.


### Existing nodes with creation/truncation flags

Open resolves the path before rejecting mutation. O_CREAT on an existing node
requires no namespace mutation; O_CREAT|O_EXCL returns EEXIST. O_TRUNC is ignored
for existing device nodes, allowing native fopen("/dev/null", "w"). Immutable
regular files still reject write access/truncation with EROFS, and creating a
missing path on an immutable mount fails with EROFS. Writable disk backends
implement regular-file creation/truncation. Directory write/create/truncate
requests fail with EISDIR.


## Path access queries

access and faccessat resolve paths using a snapshot of process credentials with
real UID/GID substituted by default. AT_EACCESS selects effective IDs instead;
supplementary groups remain in the snapshot. Both directory traversal and final
mode checks use that selection. Root still requires some execute bit on ordinary
files. W_OK on an otherwise permitted non-device node returns EROFS when its
mount is read-only; writable disk files and character devices retain their
permission checks. F_OK tests existence after authorized traversal.

Capability mode rejects ambient access queries. faccessat may use a delegated
directory with LOOKUP rights, but rejects absolute names, AT_FDCWD and parent
escapes under the existing confinement policy. AT_SYMLINK_NOFOLLOW checks the
link itself; followed targets receive the same confinement checks. Unknown
modes/flags are rejected. The
native TU_FACCESSAT operation accepts four arguments, including flags; this is
not a claim of Linux syscall binary compatibility. Access queries do not grant
access or replace the independent permission checks on open/exec.

Guest coverage requires `userspace: libc path access/real IDs/confinement passed`.
It exercises opposite real/effective UID decisions, root execute restrictions,
read-only files, path/buffer/flag errors, delegated lookup and rights removal.


## Disk authorization and symlink resolution

Ext2 and ext4 supply cached backend authorization and metadata callbacks to the
common Filesystem interface. Search, open, access/faccessat and chdir/fchdir use
`vfs::permitted`; do not bypass it with a direct mode-only Credentials check.
Callbacks consume cached metadata without I/O or allocation; writable mounts
serialize updates with inode metadata ownership. Access
still selects real IDs unless AT_EACCESS requests effective IDs. An existing open
description keeps admitted access after credentials change.

The shared resolver follows up to 40 symlinks. The submitted path is limited to
4095 bytes plus its terminator. Link targets are walked as separate fragments,
with storage sized to each target and released as it is consumed. The sum of
targets and unread suffixes can exceed 4095 bytes. Search checks apply to each
expanded component.

O_NOFOLLOW
refuses a final link; AT_SYMLINK_NOFOLLOW returns/checks the link itself. Strict
capability-directory resolution rejects absolute and `..` components in both
literal input and expanded targets. Keep this resolver policy even though the
syscall layer also checks the original string. See `ext2.md` for format, cache,
nested-mount, ACL and execution limits. Public readlink and symlink creation APIs
use the same filesystem backends. See the [Linux pathname walk](https://github.com/torvalds/linux/blob/v6.12/fs/namei.c#L2248-L2286).
