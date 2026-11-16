# Userland waves 6–7 {#userland_waves}

Userland sequence, following the completed ports/SDK, core utilities,
archive/text tools, terminal libraries/zsh and Vim waves. This page describes
the remaining designs; the Wave 6 implementation is documented separately.

| Wave | Scope |
| --- | --- |
| 6 | [Implemented TLS/HTTPS ports](https-ports.md): OpenSSL, certificate trust, curl/libcurl and GNU wget |
| 6.5 | Local users/groups, authentication, login sessions and account-switching policy |
| 7 | Selected util-linux libraries/tools including fdisk/cfdisk, upstream less and GNU ed |

Keep Tunix's native mount/umount/df and hardware queries where their interfaces
already meet the need. New ports use the existing pinned-source SDK workflow.

## Wave 6.5: multi-user design proposal

### Existing foundations

The kernel already enforces real/effective/saved user and group IDs, up to 16
supplementary groups, file modes/ACLs, credential transitions and signal access.
Sessions, process groups, controlling terminals, PTYs and direct terminal I/O
exist. Libc account lookup currently describes only bootstrap root; it is not an
authentication database. Init currently launches an interactive shell directly.

Reuse these mechanisms. Usernames and passwords remain userspace policy; numeric
credentials, descriptor rights, process identity and terminal authority remain
kernel enforcement. Account identity does not grant a signed service role or
hardware capability. See [authority boundaries](service-authority-audit.md),
[job control](job-control.md) and [PTYs](pty.md).

### Components and trust

- `/sbin/user-srv`: one supervised service for account mutation, authentication,
  login/session policy and account-switching authorization. It initially needs trusted
  root authority for conventional root-owned account files. This is broad DAC
  and credential authority, not a claim of fine-grained filesystem isolation.
  Its compiled role receives no device grants, raw input, or general service
  management rights. Existing launch validation forbids root service profiles;
  any exception must be explicit for this role and covered by policy tests.
- `/usr/bin/login`: a small privileged worker started by init for a particular
  console or delegated PTY. It owns prompting and performs the final credential
  drop and shell exec. Ordinary execution of this file grants no privilege;
  it does not need a setuid installation. A private service connection binds
  authentication to the worker incarnation, terminal and attempt. Caller-supplied
  usernames, UIDs and success flags are never sufficient launch authority.
- Init remains the supervisor and orphan reaper. It creates login workers with
  explicit terminal/connection descriptors, reports exit and respawns a clean
  prompt. It does not receive passwords or implement account/password policy.
- `terminal-srv` and `input-srv` keep their current jobs. Authentication does not
  become a dependency of ordinary reads, writes, input decoding or screen output.

Use existing authenticated IPC, scoped descriptors and process incarnations.
No general-purpose identity-token system or kernel password parser is needed.
Keep the service's dispatcher responsive while a bounded worker pool verifies
passwords; park workers through native waits, without CPU affinity or busy polling.

### Accounts, groups and public libc interfaces

Use conventional `/etc/passwd` and `/etc/group` public metadata and root-only
`/etc/shadow`. Password fields in public records contain a marker, never hashes.
Reserve existing service UID/GIDs before allocating human accounts, starting
human IDs at 1000. Service accounts are locked and have non-login shells.
Proposed defaults are `/root`, `/home/NAME`, `/usr/bin/zsh`, private home modes
and an explicit umask; `/etc/skel` supplies initial per-user configuration.

Replace the root-only libc stubs with caller-namespace file-backed lookups,
reentrant variants, enumeration, `getgrouplist` and `initgroups`. Avoid a mandatory
service RPC for each name lookup. A namespace-local name mapping is descriptive;
it cannot modify kernel identity or the authentication service's canonical data.
The login worker obtains its credential/group snapshot from the trusted service,
not from an untrusted client namespace. Reject excessive group membership rather
than silently truncating it; review the current 16-group limit during this work.

Make user-srv the online database writer. Validate names, IDs, references, shells
and group membership; use atomic per-file replacement plus a checked cross-file
update/recovery protocol. Successful administrative updates have explicit sync
boundaries; this does not change ordinary filesystem buffering. Define an
offline maintenance/import path instead of allowing concurrent unsynchronized
writers. Account removal does not reuse its UID automatically or revoke existing
processes/FDs. Membership edits apply to new login credentials by default.

### Passwords and authentication

Port libxcrypt and prefer yescrypt for new password hashes, retaining its standard
encoded algorithm/salt/cost format. Reuse upstream implementations, known-answer
tests and capability-selected optimization; do not create a Tunix password hash.
Use the native secure random source for salts. Bound accepted cost parameters and
concurrent hashing memory; measure latency on both development hosts. Cost policy
is configurable and is separate from authentication request admission limits.

The service provides attempt-bound authenticate, own-password change, privileged
account administration and session-query operations through separate rights.
Use kernel-authenticated caller credentials, deadlines, bounded retries and
rate limiting. Unknown users use comparable verification work and generic
failure responses. Passwords are never command arguments, environment variables,
terminal echo or log content; clear temporary storage when finished.
Root, locked accounts, password expiry and empty-password handling have explicit
policy. Empty stored fields do not implicitly enable passwordless login.

### Authentication framework and account switching

User-srv is the planned native home for PAM-like authentication, account checks,
password changes, credential establishment policy and session open/close hooks.
It also owns authorization for `su`, `sudo` and future equivalent frontends.
Keep account storage, authentication conversations, policy evaluation and session
tracking as separate modules inside that service, not separate daemons.
The client conversation API supports typed prompts/responses, cancellation,
noninteractive operation and future additional factors. A client-supplied policy
name is not authority: frontend identity and delegated connection rights restrict
which actions and authentication profiles it may request.

Authentication and authorization remain separate decisions. A correct password
does not grant arbitrary root execution. Account-switch rules identify the
kernel-authenticated invoking identity, target user/groups, action, executable,
arguments, environment/working-directory policy and applicable session context.
`sudo`-style requests normally authenticate the invoking user; `su`-style
requests normally authenticate the target account. Explicit administrative policy
can select other behavior. Evaluate current policy even when authentication is
cached. Cache recent authentication server-side with monotonic expiry, bound to
the relevant login/terminal context and account/policy generations; it is not a
transferable root credential and is discarded on service restart.

Unprivileged `su`/`sudo` clients do not change their own UID after receiving a
success boolean. User-srv authorizes an exact launch through a small trusted
privileged execution worker, extending the init/login worker arrangement.
Bind admission to the caller incarnation and approved action; retire it after
use or failure. Use retained executable backing or an equivalent checked
prepare/exec mechanism so the approved image and executed image cannot diverge
through pathname replacement or a caller-selected namespace. Descriptor-based
exec is not currently exposed; its required internal/public support must be
designed rather than assumed. Close unrelated FDs, sanitize environment, honor
confinement/no-new-privileges policy and apply groups/IDs before target exec.
Ordinary account switching cannot acquire service/device roles or silently
recover namespace authority. Root-authorized administration is a distinct policy.

Keep native rules and APIs explicit first. Full `/etc/sudoers` grammar and the
PAM application/module ABI are later compatibility work, not competing policy
engines. A future `libpam` adapter forwards supported application operations to
user-srv; it must not claim arbitrary Linux/BSD module compatibility. Account
switching is broader than simply porting the sudo executable. It must cover
terminal foreground handoff, job control, child status/signals and session
cleanup, reusing existing PTYs when required. Authentication/authorization IPC
occurs at setup; subsequent command I/O retains the ordinary terminal/network
paths without a user-srv call per operation.

### Login and logout

1. Init starts a clean login worker with only its terminal, service connection
   and explicitly selected session resources. No account database, service
   operating or device-management descriptors reach the eventual shell.
2. The worker establishes its POSIX session/controlling terminal and prompts for
   username and password. Disable echo successfully before accepting a password;
   restore modes on failure, interruption and exit.
3. user-srv verifies the attempt and returns a trusted account/group/policy
   snapshot on that exact connection. Revalidate account generation and lock
   state at admission; do not return a reusable bearer login credential.
4. The worker installs the intended filesystem/network view, terminal ownership
   and limits, closes unrelated FDs, sets supplementary groups, then all real,
   effective and saved GIDs and UIDs. Perform these changes while single-threaded,
   verify success and never continue after a partial setup failure.
5. Set HOME, USER, LOGNAME, SHELL, PATH and TERM from policy, enter the home
   directory and exec the configured shell as a login shell. Preserve existing
   secure-exec behavior; do not carry client-controlled loader variables.
6. Existing session/foreground transitions retire direct mappings. On logout,
   hang up the old terminal session, retire old access, discard pending input,
   restore modes/ownership and start a new login worker. Password input and
   unread bytes must not migrate into a later login. Explicitly transferred FDs
   remain subject to documented existing-handle authority.

Track concurrent login records separately from POSIX SIDs, using stable process
incarnations and a small inherited login identity where needed. `setsid`, setuid
and another login by the same UID must not conflate those records. Define logout
policy for detached jobs; never terminate another login merely because it has
the same UID. User-srv failure refuses new authentication but does not stop
running shells; restart reconciles live records through kernel-backed identity
and supervisor information, not a writable user accounting file.

### Consoles, tools and scope

Propose four independent text VTs, allocated on demand, with a login prompt on
each. Reuse terminal contexts, foreground authority, screen-state parsing and
direct bindings; keep one terminal/input service pair. Route VT-switch shortcuts
through trusted input/terminal controls, serialize active-display/input changes,
and preserve each inactive screen. A visible VT is a terminal policy, not raw
keyboard/MMIO authority. PTY logins use the same authentication flow and can also
serve future remote-login frontends.

Initial tools: `passwd`, `useradd`, `usermod`, `userdel`, `groupadd`, `groupmod`,
`groupdel`, `id`, `groups`, `whoami`, `who` and `users`. Reuse working coreutils
commands and adapt account-management references from shadow-utils/FreeBSD where
useful. `getlogin[_r]` describes the login identity, not simply the effective UID.
Design the native authentication/session and account-switching interfaces in
Wave 6.5. Stage the `su`/`sudo` frontends and privileged execution after the login
path is qualified. Full PAM ABI/module compatibility, sudoers syntax, directory
accounts and per-user service managers remain follow-on work within the same
architecture; they do not imply another authentication or sudo-policy service.

Recommended normal boot is an authenticated console prompt. Explicit development
autologin remains configurable; no distributed default password. First-use
provisioning and embedded recovery need deliberate policy before implementation.
Recovery remains independent of user-srv and the ported userland, with physical
maintenance access documented rather than presented as an authentication barrier.

### Implementation checkpoints and acceptance

1. Audit UID/group, role, credential, devfs/TTY, namespace, IPC peer-credential,
   signal/observation and descriptor inheritance boundaries for real non-root
   users. Publish account layouts, ID reservations and resource bounds.
2. Implement account lookup/group libc and image provisioning; verify existing
   ports, file ownership/ACLs and numeric-ID fallback for unknown names.
3. Port password hashing; add modular user-srv, authenticated management and
   conversation protocols, account-switch policy interfaces and administrative
   tools with mutation/recovery tests.
4. Add init/login launch and session tracking, credential-drop/error coverage,
   login-shell startup, logout/respawn and explicit development autologin.
5. Add VT contexts/switching and simultaneous console/PTY logins, preserving the
   existing direct terminal path and admission/lifetime rules.
6. Qualify BIOS/UEFI, native N100 input, production LTO and required/AUTO/masked
   service execution. Exercise cross-user permissions, groups/ACLs, signals,
   process observations, account locks, service loss, stale attempts, failed
   setup/copyout and logout with retained descriptors. Measure hashing resource
   use, login latency and unchanged steady-state terminal/lookup costs.

Before implementation, confirm VT scope and normal/demo first-login provisioning.
These recommendations do not authorize changing an existing installation's
accounts or exposing a default password.

### References

- [libxcrypt](https://github.com/besser82/libxcrypt): password hashing and crypt interfaces.
- [shadow-utils](https://github.com/shadow-maint/shadow): account tools and file handling.
- [FreeBSD login](https://man.freebsd.org/cgi/man.cgi?query=login&sektion=1&format=html): login policy and environment.
- [systemd-logind](https://www.freedesktop.org/software/systemd/man/260/systemd-logind.service.html): comparison for session supervision, not a dependency.
- [Linux-PAM application API](https://github.com/linux-pam/linux-pam/blob/master/libpam/include/security/pam_appl.h): authentication/account/session API reference.
- [Sudo policy documentation](https://github.com/sudo-project/sudo/blob/main/docs/sudoers.man.in): authorization, authentication and execution-policy reference.
