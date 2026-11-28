# Accounts, authentication and console logins {#multi_user}

Tunix keeps numeric credentials, sessions, TTY authority and descriptor rights in
the kernel. The signed `/sbin/user-srv` supplies local account/password policy,
account edits and a login roster. `/usr/bin/login` is a clean init-started root
worker, **not setuid**; ordinary execution grants no privilege. Authentication
uses low-frequency control IPC. Terminal and network data retain their existing
shared-memory paths without an authentication RPC per operation.

## Authority and account files

Public, namespace-local `/etc/passwd` and `/etc/group` back libc lookups,
enumeration, reentrant interfaces, `getgrouplist` and `initgroups`. They describe
names, not authority. A namespace's replacement files cannot grant credentials
or change user-srv's canonical account snapshot. `getlogin[_r]` reports the
kernel's inherited login identity; it does not infer a name from effective UID.

`user-srv` is role 9, a singleton root software provider. This is an explicit
exception to the usual nonroot service policy: it needs broad DAC/credential
trust for conventional account files. It receives no device grants, raw keyboard
input, general service-launch rights or authority to publish other services.
Threads are scheduler-managed. The service cannot fork its password/database
heap into another process; login uses a separate clean worker.

| Identity | Enforcement or policy |
| --- | --- |
| Real/effective/saved IDs, supplementary groups | Kernel permissions and credential transitions |
| Signed service role/device grants | Kernel launch policy; account identity cannot acquire them |
| Login ID | One-time kernel assignment by a root, single-task controlling-session leader; inherited across fork/exec and retained across setuid |
| Account/password authorization | user-srv's private canonical snapshot and current revision |
| IPC peer stamp | Kernel connection-time PID/incarnation, credentials, login and TTY snapshot; retained descriptor authority, not continuous credential attestation |
| Session roster | Observation keyed by exact login/process incarnation; never a bearer authentication token |

This audit reuses existing mechanisms rather than introducing another capability
or namespace system. Root login workers close their authenticated conversation
before dropping privileges and execing a shell. The inherited connect-only
account directory allows discovery; each connection is authorized independently.
Other service operating descriptors and inherited device ceilings are removed.

One writer gate serializes canonical replacements and final admissions. Readers
briefly lock the published account state to pin an immutable revision, then
release the lock before hashing. Editors copy a private candidate and recheck
its base revision at commit. The last reader wipes a retired revision. `/etc/tunix-users/accounts` is the authoritative root-only
store; `/etc/passwd`, `/etc/group` and `/etc/shadow` are projections. Canonical
replacement precedes projection. A failure after that publication reports a
possibly committed/degraded result; clients must not blindly replay it. Restart
repairs projections from the canonical store. Initial import preserves existing
IDs, locked hashes and shadow aging. Once canonical data exists, offline edits to
projections are not an online account-management interface.

Root is UID/GID 0. Service UID/GIDs 1–8 are reserved, including 8 for the storage broker. New human IDs start
at 1000 and advance monotonically; deletion does not automatically reuse IDs,
remove homes, revoke existing descriptors or rewrite live process credentials.
Accounts, groups and membership lists grow with the stored records. The loader
grows its line buffer as needed and indexes account names for group and shadow
references. Edits allocate a private clone before publication. The account
credential vector supports 65,536 groups including the primary group. The
account service rejects larger per-account membership sets before publication.

## Passwords and admission

Pinned libxcrypt supplies standard yescrypt records with independent entropy
salts. Bounded SHA-512 crypt and bcrypt imports are accepted; locked, empty and
unsupported records cannot become passwordless login. Unknown/locked accounts
perform dummy hash work and return generic login failures. Password aging uses
shadow days; expired-password change is bound to the verified attempt.

Each hash worker owns its scratch. Temporary phrases are explicitly wiped and
are never arguments, environment variables, public records or logs. Frontends
turn off terminal echo before prompting and restore it on EOF, errors and caught
signals. The wire request has bounded password fields; transports do not replay
unknown mutation outcomes. This does not promise cryptographic erasure of every
CPU/cache/library-internal copy.

`/etc/user-srv.conf` is optional, root-owned and not group/world-writable.
The loader sizes its buffer from the checked file length. Configuration is parsed
once before readiness; malformed/duplicate/unknown keys
refuse startup. Restart applies changes; existing logged-in shells keep running.

| Setting | Default | Accepted range |
| --- | --- | --- |
| `workers` | 2 | Positive count, subject to thread and memory admission |
| `password_cost` | 5 | 3–7, yescrypt work parameter |
| `attempts` | 16 | 1–64 costly requests per invoking UID/window |
| `rate_window_ms` | 10000 | 1000–60000 |
| `denied_delay_ms` | 1000 | 100–5000 |
| `conversation_timeout_ms` | 60000 | 10000–300000 |

Conversations allocate as clients connect. Workers dequeue jobs in publication
order, and delayed replies remain with the dispatcher. A disconnect cancels
queued work. An executing worker retains its request and proof until it finishes.
Rate windows allocate by the kernel-stamped invoking UID and expire in time order.
Reconnecting does not reset an active window. A service restart resets ephemeral
rate/cache state. Success still requires current policy and a matching account revision.
The roster allocates one record per admitted login incarnation, with ordered
listing and exact retirement by identity.

## Boot, logout and VTs

Fresh normal images create locked root/service accounts and an explicit
first-boot marker. The provider reads the marker during startup, checks it again
at setup commit and clears its cached flag after successful provisioning. Restart
the provider after provisioning an image externally. Status and roster reads use
in-memory state and can observe the prior complete revision during store I/O.

The first console provisions a named member of the `admin` group with a
private group, home and password. Direct root password login starts locked. `make demo`
selects `ROOT_LOGIN_POLICY=demo` for its fresh image. At the console, enter
`root` and press Enter at the password prompt. The demo image uses the normal
authenticated login path with an empty root password. Normal image creation
preserves existing disks. A truly legacy image lacking all three account files is
migrated once with explicit root-console autologin; partial existing databases
fail validation. Missing login policy on an existing account installation selects
authenticated login.

`/etc/login.conf` accepts exactly one line: `mode=firstboot`, `mode=login` or
`mode=autologin`. It is root-owned and not group/world-writable. Autologin also
requires service-side policy; passing a login command-line option is insufficient.
Embedded recovery remains physical maintenance access, not an installation or
authentication barrier.

After final attempt-bound admission, login publishes terminal ownership, closes
its auth connection, installs a clean environment/home/umask, removes unrelated
FDs/device rights, sets all groups/GIDs/UIDs and execs the configured login shell.
Login sends init a single admission record before handing control to the shell.
Init retries an exact session close until acknowledged or already absent, then
reuses that VT. A replacement provider receives only confirmed admissions from
surviving workers, including their original terminal generation and start time. Service failure refuses new authentication without breaking
existing shell data paths. Provider restart is bounded; startup errors leave PID 1
alive for diagnostics/power control rather than unlocking a console.

Tunix offers 63 physical endpoints from `/dev/tty0` through `/dev/tty62`, matching
the Linux virtual-console capacity. Alt-F1 through Alt-F12 select the first
12. Alt-Left and Alt-Right cycle through the full range. The input service
sends one role-private action per key press.
[Linux console limit](https://github.com/torvalds/linux/blob/v6.12/include/uapi/linux/vt.h)

One terminal/input service pair serves the console set. Opening a terminal
data path or selecting a VT allocates its line discipline, screen and parser
state on demand. Ordinary work scans visit allocated consoles. Inactive screens,
unfinished input and foreground sessions stay with their own endpoint. Login
workers start on first activation. Init checks the activation mask in its
existing 100 ms maintenance loop. Terminal I/O adds no per-byte check.
[Linux console allocation](https://github.com/torvalds/linux/blob/v6.12/drivers/tty/vt/vt.c)

Logout withdraws direct bindings, resets modes/input, restores root-owned 0600
devfs metadata and advances a distinct open-description epoch. Previously opened
ordinary physical TTY FDs, including those held by another session, read EOF,
write/control with EIO and poll HUP after retirement. Foreground job changes do
not retire those FDs. Kernel-created diagnostic console sinks are separate;
users cannot request their nonrevocable marker. Ordinary PTYs retain their own
existing lifecycle rules. There is no per-UID logout kill that could terminate a
different login by the same person.

New default homes are private 0700 directories. The service copies regular
files, directories and literal symlinks from `/etc/skel` before publication.
It streams file data and allocates traversal state per open directory. File
descriptor, memory and filesystem admission govern the walk. Writable or
untrusted skeleton entries and unsupported file types are rejected.
[Linux Shadow skeleton copying](https://github.com/shadow-maint/shadow/blob/4.17.4/lib/copydir.c)

A root-only pending-home record supports rollback or completion. Children
transfer first and top-directory ownership transfers last. Recovery stops
walking a home once the top directory belongs to its new user.

## Native tools and service API

`passwd [USER]` prompts without exposing phrases. Ordinary users authenticate
with their own password to change it. Root can set another account's password.
Members of `admin` are trusted as machine administrators. After authenticating
with their own password, they can authorize account edits through `user-srv`,
including setting a password for root. The service binds authorization to the
connection, login, terminal, expiry and account revision. It rechecks authority
at publication. An edit invalidates the cached authorization. The invoking
process retains its numeric credentials.

`useradd`,
`usermod`, `userdel`, `groupadd`, `groupmod`, `groupdel` and `userctl member` are
small native administration frontends, with explicitly supported options in
usage output. `useradd -m NAME` creates a private group/home in the same account
transaction. Home creation currently supports `/home/NAME`; deleting/renaming an
account does not silently move or remove files. `who`/`users` read the live roster.
Full-userland `id`, `groups` and `whoami` use the public libc database.

[tunix/user_service.h](../include/tunix/user_service.h) defines the versioned copied
control protocol. Clients inherit `TUNIX_USER_FD`, a connect-only directory, and
verify the exact provider incarnation before sending secrets. They must preserve
unknown outcomes, revision checks and connection-bound attempt state. Headers
for the private client and account modules document lifetimes and concurrency.

Credential replies carry up to 16 groups inline. Clients that request
`TU_USER_EXTENDED_GROUPS` receive larger vectors in one sealed descriptor and
an exact count. A legacy login exchange fails if the complete list cannot fit.
Metadata-only lookups and remote-auth replies can omit the group vector.
Console login installs the exact session vector through `setgroups`. For SSH,
the signed provider submits the complete vector to the kernel's one-use
session handoff.

Native policy already separates login/su target authentication from sudo invoker
authentication and admin authorization. **Privileged su/sudo execution and their
frontends are subsequent work**, as approved in the Wave 6.5 plan: an unprivileged
client must not elevate from a success boolean. That work needs exact checked
executable/argv/environment/namespace admission and terminal child lifecycle.
Full PAM/module ABI, sudoers grammar and directory accounts remain future
compatibility work in the same service, not parallel policy engines.

## Validation

Host targets cover account parsing, packing, enumeration, database recovery,
hash known answers, startup configuration and home preparation. The large-store
fixture commits and reloads 6,600 extra accounts and 320 groups. Libc coverage
includes a group with 16,000 members and caller-buffer exhaustion.
`test-userspace` covers kernel login identity/peer credentials, inheritance,
credential separation and retired physical TTY descriptions. `test-user-service`
uses a real ext2 root for auth, setup, privacy, account tools, 64 live
conversations, 192 roster entries and provider replacement. `test-login` types
first-boot setup, failed/successful login,
logout/relogin and simultaneous VTs, checking physical text cells; `-uefi`
selects the equivalent firmware fixture. VM tests run sequentially. Emulator
results do not by themselves qualify native N100 USB input or hashing performance.


The 2026-11-16 9950X qualification passed the complete host suite and native
userspace regression; BIOS and UEFI account/root tests; typed provisioning,
password interruption/change, administrator edits without UID elevation,
logout/relogin and four simultaneous VTs; full-LTO UEFI; required MWAITX,
AUTO and masked fallback; AMD BIOS and Intel UEFI USB shells; GNU coreutils
(1,246 checks/152 executions); and zsh/ncurses/Readline/bc editing and job control.
Default-cost yescrypt generation was approximately 17 ms in a functional VM run,
not a pinned performance comparison. N100 hardware testing is explicitly deferred;
no physical deployment or installed-account changes occurred in this work.

## Storage authorization

The [scoped storage broker](storage-capabilities.md) delegates account policy to
user-srv without issuing a transferable login/authentication token. Its init-bound
connection must match the kernel-made proof of the actual storage requester and
the exact broker incarnation/image. A nonroot administrator verifies their own
password under the same account expiry, login/terminal and revision rules as
account administration. Root uses its existing administration authority. Clients
cannot substitute a UID or a password-success flag for that proof. The returned
decision applies only to this conversation; kernel storage grants enforce the
resulting descriptor's scope independently of both services.
