# Switching accounts with su and sudo {#account_exec}

A first-boot administrator can use `sudo -i` to start a root login shell while
root's password stays locked. Enter the **administrator's own password**.
Use `exit` to return to the original shell.

`su` authenticates the **target account**. For example, `su - timothy` starts
Timothy's login shell and changes to his home. A locked password prevents
password-based `su`, including `su -` on a fresh installation. The demo's
blank console password cannot authorize an account switch by another user.

## Commands

| Invocation | Behavior |
| --- | --- |
| `sudo command args...` | Run one executable as root. Use `--` to finish option parsing. |
| `sudo -u name command args...` | Run as the named account with its complete group list. |
| `sudo -s` or `sudo -i` | Start the target's shell. Only `-i` requests a login shell and changes to its home. An optional command and its arguments pass through the shell as separate words. |
| `sudo -v` | Authenticate or refresh the terminal's timestamp without running a command. |
| `sudo -n` with a command or `-v` | Fail instead of prompting. Foreground terminal checks still apply. |
| `sudo -l` | Report machine-administrator eligibility without refreshing a timestamp. |
| `sudo -k` or `sudo -K` | Forget the current terminal's timestamp or all timestamps for the invoking UID. |
| `su [name]` | Start that account's configured shell. Omitting the name selects root. |
| `su - name`, `su -l name`, `su --login name` | Request a login shell. Failure to enter the home directory cancels the switch. |
| `su name -c 'shell code'` | Pass one command string to the target's shell for interpretation. |

The invoking shell still handles pipes and redirections. To redirect as the
target user, put the redirection inside an explicit shell command, for example
`sudo sh -c 'id > /root/identity'`. Password input always uses the controlling
terminal, leaving stdin for the command.

Both tools return the command's exit status or 128 plus its terminating signal.
The tools use 2 for usage errors, 1 for most admission errors, 127 for a missing
path and 126 for a rejected executable format.

## Policy and lifetime

The unprivileged frontends in `tunix-tools` have no setuid bit. The signed
[account service](multi-user.md) checks its canonical database. Members of
`admin` are machine administrators with access to **any command**. There are
no per-command rules or environment-preservation switches. UID 0 can act
without another password, subject to the same process and terminal checks.

| Authority | Scope and retirement |
| --- | --- |
| Password prompt | One connection, immediately following packet, launch serial and account revision. Rate limiting and password aging use the account service's existing policy. |
| Sudo timestamp | Invoking UID, original login, controlling-terminal attachment and account revision. Survives shell job changes. A fresh PTY, another login or a restarted provider starts cold. |
| Lifetime | Sliding five minutes by default. Set `sudo_timeout_ms=0` in `/etc/user-srv.conf` and restart the service to require fresh authentication every time. |
| Account edits | The writer invalidates timestamps and outstanding approvals before changing the store. Even a failed edit can require reauthentication. |
| Command approval | One exec attempt by the exact process image within 30 seconds. Replacement, cancellation, ordinary exec or exit releases the request. A fork child inherits no approval. |
| Other operations | Switching users never populates the sudo cache. A timestamp cannot authorize account edits, storage policy requests, an SSH login or a screen unlock. |

The server records final reviewed decisions in `/var/log/account.log` when it
can append to a private root-owned file. Records identify the login, process,
terminal, program device/inode, request, database revision and admission result.
Passwords, argument strings and environment values stay out of the log.
An admission record says nothing about subsequent exec success or exit status.
Logging is best-effort and occurs outside the account writer gate.

## One-use secure exec

Include `<tunix/account_exec.h>` for the `TU_LOGIN_CONTROL` extension and
the local `user-srv` operations. They reuse the request and reply records in
`<tunix/user_service.h>`, which remains sufficient for login and SSH clients.
The serial identifies a request. Copying it or receiving a successful RPC
reply cannot install IDs.

| Phase | Owner and checks |
| --- | --- |
| Discover | `TU_LOGIN_USERS` supplies a connect-only directory for the active foreground login. The client verifies the service incarnation before sending a password. |
| Prepare | `TU_LOGIN_PREPARE` copies the target, path, argument vector and permitted environment hints. The kernel retains the executable image, cwd and standard streams. |
| Review | `TU_USER_EXEC` names the serial. `user-srv` compares kernel-stamped connection details to `TU_LOGIN_REVIEW`. A password challenge uses the same conversation. Timestamp-only requests use `TU_USER_SUDO_CACHE` and serial zero. |
| Approve | Only the live signed provider can install the approved UID, primary and supplementary groups, home and shell via `TU_LOGIN_APPROVE`. It rechecks the pinned database revision under the writer gate. |
| Execute | `TU_LOGIN_EXEC` consumes the approval, prepares a new image and descriptor table, then rechecks the provider, foreground, process and account epoch at commit. Errors leave the caller's identity intact. |
| Retire | `TU_LOGIN_DISCARD` cancels a pending launch. `TU_LOGIN_REVOKE` invalidates outstanding approvals without walking processes. Clients never replay an uncertain outcome. |

The launcher must be a single-task, ordinary process in the boot mount
namespace with private memory and file tables, matching real, effective and
saved IDs, and a foreground controlling terminal. Capability mode,
`no_new_privs`, a service role or an active executable profile excludes it.
The account directory allows discovery across exec. An ordinary account
conversation stays bound to the process image that connected. Children
and replacement images must open their own conversations.
An [SSH](openssh.md) session needs a PTY. A background or batch job cannot
use a cached timestamp to bypass these requirements.

### Handling failures

The syscall returns negative errno values. The service reports positive
errors in `tunix_user_reply.error`. A password challenge is a successful
reply carrying `TU_USER_NEED_PASSWORD`.

| Result | Client action |
| --- | --- |
| `TU_USER_NEED_PASSWORD` | Prompt on `/dev/tty` with echo disabled or stop for `-n`. Answer on the same connection with `TU_USER_VERIFY`. |
| `EPERM` or `EACCES` | Report the denial. A failed password, policy check or file permission check can prevent launch. |
| `ESTALE` | Discard the request. A fresh invocation must prepare the command and obtain a new review. |
| `EAGAIN` or `EBUSY` | Respect rate limits or wait for the shared process state to retire. Avoid a retry loop. |
| Lost reply | Close the conversation and discard the pending launch. Only the explicit exec syscall can run the command. |

## What crosses the switch

| State | Contract |
| --- | --- |
| Executable | Bare names use `/usr/bin:/bin:/usr/sbin:/sbin:/recovery/bin`. The caller must be able to resolve and execute the selected image. The target must reach the same image and have execute access. Set-ID images and `nosuid` or `noexec` mounts are refused. |
| Scripts | The interpreter path must be absolute. The target receives a read-only snapshot through `/dev/fd` and must have read permission on the script. |
| Identity | All real, effective and saved IDs switch together. The kernel preserves the original login identity for `getlogin()`, accounting and the roster. No second desktop or console login is registered. |
| Environment | The kernel supplies `HOME`, `SHELL`, `USER`, `LOGNAME` and a fixed `PATH`. Only validated `TERM`, `COLORTERM` and `LANG` hints carry over. The new image uses the system time zone. The secure loader receives `AT_SECURE`. |
| Working directory | Non-login commands retain an accessible cwd or fall back to `/`. The new image starts with umask `0022`. |
| Descriptors | Standard byte streams, a fresh account directory, an optional verified storage discovery directory and any script snapshots. Missing and close-on-exec standard slots use `/dev/null`. No inherited GUI connections, service conversations, device grants or unrelated files. |

With all three streams on the foreground terminal, a clean embedded login
worker starts under the target IDs. It creates a [PTY](pty.md), gives the
command its own foreground group and executes the pinned program. The
unprivileged relay forwards bytes and window size changes, restores the
terminal on stop and resumes input after `fg`. Disconnect hangs up the command.

Pipelines and redirected commands use direct exec. No password broker or
PTY relay remains in that data path. Ordinary resource limits, scheduling
and network context continue to apply.

## Validation

| Target | Coverage |
| --- | --- |
| `test-user-auth`, `test-user-config` | Password policy, expiration, administration, timestamp indexing, invalidation and disabled caching |
| `test-account-exec`, `test-account-exec-uefi` | First-boot administrator, PTY and pipeline use, immutable requests, extended groups, shared state, library aliases, provider replacement, audit and cached launch timing |
| `test-account-tvvt` | Interactive `sudo -i` in packaged zsh, job control and return to the desktop terminal without passing desktop credentials |
| `test-openssh`, `test-openssh-uefi` | Independent SSH PTY timestamps and rejection of non-PTY requests |

The console fixture times two warm paths from fork through wait. The first
prepares and executes the probe directly through the native API. The second
runs `sudo -n` on the same probe and includes the CLI, relay, monitor and PTY.
Both check the resulting IDs, secure environment and exit status. The tests
exclude keyboard and password verification time from these measurements.
