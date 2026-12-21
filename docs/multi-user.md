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
| IPC peer stamp | Kernel snapshot of the connecting process, credentials, login and TTY. Account switches also check the live process image and foreground job. |
| Session roster | Observation keyed by exact login/process incarnation; never a bearer authentication token |

Root login workers close their authenticated conversation before dropping
privileges and execing a shell. The shell inherits a connect-only account
directory. Each ordinary account connection belongs to the process image
that opened it. A child or replacement image must reconnect. Login removes
other service operating descriptors and inherited device ceilings.

One writer gate serializes canonical replacements and final admissions. Readers
briefly lock the published account state to pin an immutable revision, then
release the lock before hashing. Editors copy a private candidate and recheck
its base revision at commit. The last reader wipes a retired revision.

The service commits the root-only store at `/etc/tunix-users/accounts` before
updating `/etc/passwd`, `/etc/group` and `/etc/shadow` from it.
A failure after that publication reports a
possibly committed/degraded result; clients must not blindly replay it. Restart
repairs projections from the canonical store. Initial import preserves existing
IDs, locked hashes and shadow aging. Once canonical data exists, offline edits to
projections are not an online account-management interface.

## UID and GID allocation

UIDs and GIDs have separate allocation histories. The same ranges apply to
each. Neither an account number nor its name grants a [signed service
role](service-identity.md).

| Range | Purpose | Allocation |
| --- | --- | --- |
| 0–99 | Core Tunix components | Fixed at build time. Account tools cannot allocate these numbers. |
| 100–999 | System services and groups | Fixed package reservations start at 100. Local system IDs count down from 999, skipping reservations and imported IDs. Exhaustion returns `ENOSPC`. |
| 1000 and up | Login users and ordinary groups | Separate monotonic counters. Deleting a record never reissues its ID or removes files, open descriptors or live process credentials. |

Fresh images and the empty-store bootstrap read the same fixed identities
from `include/tunix/internal/account_ids.def`. Each gets a matching primary
group. Only root has a login shell by default.

| ID | Identity |
| --- | --- |
| 0 | Root, including the privileged account and display policy services |
| 1–8 | EDU, NIC, terminal, input, compatibility, stream, network and storage |
| 9–10 | Vacant for compatibility with earlier OpenSSH installations |
| 11–13 | GPU drivers, device policy and the unprivileged graphical greeter |
| 100–101 | `sshd` and `sshd-auth` when [OpenSSH](openssh.md) is installed |
| 102 | `messagebus` for the [system bus](desktop-bus.md) |
| 103 | `udisks` for the unprivileged device bridge |

Every fresh image includes an empty `admin` system group. First-boot setup
creates the administrator's private group and adds the account to `admin`.
A user named `admin` gets a private group named `admin-login` so that the
name alone never grants membership.

Existing installations keep their numeric owners, including older `admin`
groups and SSH accounts. Review local conflicts before changing a daemon's
profile. The account tools protect IDs below 1000 from rename and deletion,
so removing a package cannot free its IDs for a different owner.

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
| `sudo_timeout_ms` | 300000 | 0–4294967295. Zero disables reuse. |

Conversations allocate as clients connect. Workers dequeue jobs in publication
order, and delayed replies remain with the dispatcher. A disconnect cancels
queued work. An executing worker retains its request and proof until it finishes.
Rate windows allocate by the kernel-stamped invoking UID and expire in time order.
Reconnecting does not reset an active window. A service restart resets ephemeral
rate/cache state. Success still requires current policy and a matching account revision.
The roster allocates one record per admitted login incarnation, with ordered
listing and exact retirement by identity.

## Boot, logout and VTs

| Boot image or policy | Console behavior |
| --- | --- |
| Fresh normal image | Root and service accounts start locked. The first console provisions a named member of `admin` with a private group, home and password. |
| Fresh `make demo` image | Log in as `root` with an empty password at the graphical greeter to open the TVVT desktop. `DEMO_LOGIN_POLICY=demo` uses the text greeter with the same account. |
| Existing accounts | Normal image creation preserves the disk. Missing login policy selects authenticated login. A partial account database fails validation. |
| Legacy disk missing all three account files | Perform the one-time migration with explicit root-console autologin. |
| Embedded recovery | Provides physical maintenance access. |

`/etc/login.conf` is root-owned, denies group/other writes and accepts exactly one line: `mode=firstboot`, `mode=login`, `mode=graphical` or `mode=autologin`. Autologin also requires service-side policy. A login command-line option cannot grant it.

The provider reads the first-boot marker at startup, rechecks it at setup commit and clears its cached flag on success. Restart it after external provisioning. Status and roster queries can see the preceding complete revision during store I/O.

### From admission to logout

After final attempt-bound admission, login publishes terminal ownership, closes
its auth connection, installs a clean environment/home/umask, removes unrelated
FDs/device rights, sets all groups/GIDs/UIDs and execs the configured login shell.
Login sends init a single admission record before handing control to the shell.
Init retries an exact session close until acknowledged or already absent, then
reuses that VT.

A replacement provider receives only confirmed admissions from
surviving workers, including their original terminal generation and start time. Service failure refuses new authentication without breaking
existing shell data paths. Provider restart is bounded; startup errors leave PID 1
alive for diagnostics/power control rather than unlocking a console.

### Virtual terminal selection

| Action | Result |
| --- | --- |
| Alt-F1 through Alt-F12 | Select one of the first twelve physical endpoints. |
| Alt-Left or Alt-Right | Cycle through all 63 endpoints, `/dev/tty0` through `/dev/tty62`. |

The input service sends one role-private action per press. Capacity follows the [Linux console limit](https://github.com/torvalds/linux/blob/v6.12/include/uapi/linux/vt.h).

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

| Command | Result |
| --- | --- |
| `useradd -m timothy` | Creates a locked login account, its private group and `/home/timothy` in one transaction. Use `passwd timothy` to set its password. |
| `useradd -r spooler` | Creates a locked system account and private system group. Defaults to `/nonexistent` and `/usr/sbin/nologin`. No home is created without `-m`. |
| `groupadd --system spool` | Allocates a system group. Both creation tools accept `-r` and `--system`. Plain `groupadd` creates ordinary groups except for the policy group `admin`. |
| `useradd -r -g spool printd` | Uses an existing primary group. Fixed package accounts require their matching reserved group. |
| `groupadd -f staff` | Create the group if it does not already exist. |
| `groupmod --new-name team staff` | Rename a group while preserving its ID and memberships. |
| `usermod -l tim -s /bin/sh timothy` | Rename the login and change its shell. Renaming and deletion leave home directories in place. |
| `who`, `users` | Read the live roster. Full-userland `id`, `groups` and `whoami` use the public libc database. |
| [`su` and `sudo`](account-exec.md) | Switch to another account's shell or run an administrative command in the foreground login. |

### Supplementary groups

**Use `-aG` to keep existing memberships.** Plain `-G` replaces the entire
supplementary list. The primary group is separate and changes only with
`-g`. Names and numeric GIDs can be mixed in one comma-separated list.

| Command | Effect |
| --- | --- |
| `usermod -aG admin timothy` | Add Timothy to the machine administrators. |
| `usermod --append --groups staff,team timothy` | Join both groups without dropping any others. |
| `usermod -rG staff timothy` | Remove only the supplementary membership in staff. |
| `usermod -G team timothy` | Keep only team as a supplementary group. |
| `usermod -G '' timothy` | Clear all supplementary groups. |
| `useradd -m -G staff,team timothy` | Create an account with both memberships and a home. |

Use `id timothy` to check the account. Log in again to refresh process
credentials. The account service checks administrator policy against its
current database. It resolves the [group list](../include/tunix/group_edit.h)
and publishes it together with the other edits. An unknown group rejects
the whole change.

[tunix/user_service.h](../include/tunix/user_service.h) defines the versioned copied
control protocol. Clients inherit `TUNIX_USER_FD`, a connect-only directory, and
verify the exact provider incarnation before sending secrets. They must preserve
unknown outcomes, revision checks and connection-bound attempt state. Headers
for the private client and account modules document lifetimes and concurrency.
Set `TU_USER_CREATE_SYSTEM` on `TU_USER_ADD` or `TU_GROUP_ADD` to request a
system ID. The same administrator and revision checks apply to both ranges.

Credential replies carry up to 16 groups inline. Clients that request
`TU_USER_EXTENDED_GROUPS` receive larger vectors in one sealed descriptor and
an exact count. A legacy login exchange fails if the complete list cannot fit.
Metadata-only lookups and remote-auth replies can omit the group vector.
Console login installs the exact session vector through `setgroups`. For SSH,
the signed provider submits the complete vector to the kernel's one-use
session handoff.

For [local account execution](account-exec.md), `user-srv` approves one
kernel-prepared exec. The terminal's sudo timestamp is independent of the
authorization for account edits above. Tunix uses local account policy and
has no PAM module ABI, sudoers language or directory accounts.

## Add a desktop administrator

In **TVVT Settings → User Management**, unlock with your own administrator
password. Select **New User**, enter the login and full name, choose
**Administrator**, enter the new account password twice and select **Add User**.
Root only needs to click **Unlock**. To promote an existing user, select
their account and change its type. Leave the password blank to keep it.

The equivalent commands as root on a fresh demo are

```sh
useradd -m -G admin timothy
passwd timothy
```

On older installations missing the group, run `groupadd -f admin` first.
For an existing login, use `usermod -aG admin timothy` instead of creating it.
Sign in as Timothy and use **Timothy's own password** for `sudo -v` and
the Date & Time unlock. The admin group grants full machine administration.

| Action | Policy |
| --- | --- |
| Create | Provision a private group and home, password and optional admin membership together. The service creates the admin group if needed. |
| Edit | Change the display name, reset a password or toggle administrator membership. Other supplementary groups remain intact. A password reset also unlocks a password-locked account. |
| Remove | Confirm removal. The home directory, private group and existing sessions remain. |
| Protected accounts | The GUI excludes service accounts and protects root and the signed-in account. Use `passwd` to change your own password. |

## Graphical administration

TVVT Settings uses a private [settings conversation](../include/tunix/system_settings.h)
with the active `user-srv`. The app continues to run as the signed-in user.
The [Date & Time](fast-clock.md#date-and-time-settings) and User Management
pages require separate approvals. An unlock on one cannot authorize the other.

| Step | Enforcement |
| --- | --- |
| Read | The kernel checks the live local login and unlocked physical seat. A connect-only directory lets the app find and verify the account provider. Other local users can read the public settings when their login is active. |
| Unlock | A member of `admin` supplies their own password. Root explicitly unlocks without a password. The service records the reviewed values on this connection for up to five monotonic minutes. |
| Apply | The service checks the caller's process incarnation, exec image, UID, login, seat activation and account revision again. It consumes the approval and refuses stale settings. Only the typed edit for the approved page is available. |
| Retire | Leaving the page closes the endpoint. Locking the seat, replacing the process image or restarting the provider invalidates the approval. An interrupted reply requires a fresh read before deciding what to do next. |

The grant has no bearer token or command argument. It is independent of
the terminal's sudo timestamp. The account service serializes time edits
and releases the account publication lock before filesystem or runit I/O.

## Validation

Host targets cover account parsing, packing, enumeration, database recovery,
hash known answers, startup configuration and home preparation. The large-store
fixture commits and reloads 6,600 extra accounts and 320 groups. Libc coverage
includes a group with 16,000 members and caller-buffer exhaustion.
`test-userspace` covers kernel login identity/peer credentials, inheritance,
credential separation and retired physical TTY descriptions.

`test-user-service`
uses a writable disk root for auth, setup, privacy, account tools, 64 live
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
