# Capability profiles {#capability_profiles}

A capability profile lets an administrator give a particular executable a scoped
operation when a particular UID launches it. Ordinary exec uses the normal UID,
descriptor and namespace rules. Profiles apply to disk programs, including
runit daemons and locally built binaries. Kernel-signed Tunix services retain
their existing launch and hardware policies.

## Local enrollment

For example, to let a root-operated supervisor start a daemon as UID/GID 1001
with IPv4 and IPv6 TCP port 22, run as an administrator:

```sh
capctl create listener /usr/bin/example-listener
capctl stage listener 0 1001 1001 4 22 tcp6/22 -- --foreground
capctl show listener
capctl verify listener
capctl approve listener 17
```

Use the candidate number printed by `stage` in place of 17. Staging again
retires the earlier candidate. `capctl edit NAME /ENTRY` changes the draft
entry. The current generation continues until approval or disable. Include an
absolute module path before `--` to admit a late-loaded DSO and its dependencies.
Words after `--` are administrator-fixed arguments. Shell expansions during
staging are performed by the administrator's shell.

A runit run script can consist of:

```sh
#!/bin/sh
exec /usr/bin/profile-run listener
```

The same command works outside runit. The launcher supplies the name. The kernel
checks the launcher's real and effective UID, mount namespace, signed-role and
no-new-privileges state, resolves the approved entry, and performs secure exec.
It installs the specified real/effective/saved UID and GID, clears supplementary
groups, supplies an empty environment, resets cwd and umask, and closes descriptors
above stderr. The daemon can use descriptors 0–2 for supervised I/O. Choose a
dedicated, unprivileged run UID for a daemon that needs only a scoped operation.

## Scope and lifetime

| Grant at staging | Use |
| --- | --- |
| `4 PORT` or `6 PORT` | First privileged TCP bind. Additional grants use `tcp4/PORT` or `tcp6/PORT`. Ports are 1–1023. |
| `none 0` | Omit the initial TCP grant. |
| `compat-view` | Request an isolated compatibility view using `tunix_namespace_compat(TU_CAP_PROFILE_SCOPE)`. Ordinary namespace attachment, entry and retention rules apply. |
| `remote-auth` | Connect to the signed account provider using `tunix_service_connect(TU_CAP_PROFILE_SCOPE, "users", O_NONBLOCK \| O_CLOEXEC)`. Password verification returns an account description. A session monitor can also request a one-use credential decision for its own process and image. |
| `session-listener` | Fork one child eligible to launch the reviewed `NAME-session` monitor generation. Its launcher UID must match the listener’s run UID. |
| `session-monitor` | Launch through a listener handoff. With `remote-auth`, fork a session under the nonroot identity admitted by the signed account provider. |

Ordinary fork drops the profile. The listener handoff pins both generations
and becomes usable only when the child securely execs the exact monitor.
The provider binds an authenticated account to the monitor’s process and image
incarnations. The monitor has 30 seconds to redeem the decision. The kernel
rechecks provider identity and revocation, charges the child task to its new
UID, and consumes the decision when it publishes the child. The shell receives
the authenticated UID, GID, supplementary groups and login name. It inherits
ordinary descriptor authority. See [OpenSSH](openssh.md).
The signed account provider's extended admission gives the kernel the complete
group vector. The kernel copies it before publishing the one-use authorization,
then releases the monitor's group reference after the fork consumes it.

Profiled operations select the exact provider incarnation captured at exec.
Restart the client after provider replacement. Threads share grants. Fork and
ordinary exec drop them. A separate process cannot clone the granted address
space or share its descriptor table. A remote-auth endpoint checks the owning process, image and effective UID
on I/O, including when a child inherits its descriptor. Remote authentication
uses the account service's normal password, aging, revision and rate policies.
Remote sessions allocate PTYs after the account transition so the resulting
terminal belongs to the authenticated user.

`capctl status` lists the approved, live and staged generation IDs.
`capctl disable NAME` withdraws authority for future operations. Already
bound sockets, previously created namespace views and admitted requests keep
their normal lifetime. The process also retains its Unix credentials. An identical `capctl sync` preserves active clients.
PID 1 reconciles the database on a disk boot before login and runit.

## Executable identity

The manifest includes SHA-256 over the executable, PT_INTERP, transitive
DT_NEEDED libraries and explicit modules. Staging reads each member through an
immutable image-source FD. Exec and DSO mapping authenticate the source lease
used for execution. Replacing a pathname after verification cannot replace the
bytes behind that lease. The kernel caches the digest for the lifetime of the
shared source. Profiled processes can execute approved ELF segments and the
ordinary kernel-supplied userspace helpers. Anonymous, shared-memory and raw
file mappings cannot introduce executable code. Review the program's interpreters,
configuration and input handling when granting authority. A code digest attests
to bytes; the administrator still chooses what those bytes can do with a grant.

## Package and local releases

The tpkg WAL database stores reviewed generations, members, acquisition
provenance and approvals. A recipe can include a `capability_profiles` array.
For example:

```json
{"name":"listener","entry":"/usr/bin/example-listener","launcher_uid":0,"uid":1001,"gid":1001,"family":4,"port":22}
```

Optional arrays `modules`, `grants` and `arguments` supply explicit DSO paths,
additional grant names and fixed arguments respectively. Use numeric family and
port zero for a declaration that needs only service access.

`capctl stage-package listener example-package` stages a declaration from
the installed manifest. Review and approve its exact generation. During
replacement, tpkg withdraws affected live profiles, replays file updates, and
checks the new inventory and actual image closure. Automatic renewal requires
the same package, verified repository signer and admitted member paths. New
dependency paths, changed declarations, removals and signer changes require
administrator review. Unsigned and image-seeded packages use exact digest pins.

For locally maintained software, restage after editing a member, or enroll a
member-specific Ed25519 release key with `capctl trust-member NAME /PATH PUBLIC.pem`.
`capctl import-release NAME /PATH SIGNATURE` verifies a detached 64-byte signature
over the following UTF-8/ASCII fields, each followed by LF, including the last:
`tunix-cap-release-v1`, the profile name, the decimal active generation ID, the
absolute member path, and the lowercase SHA-256 hex digest of the replacement.
The generation in the signed message prevents replay after replacement. Other
members, dependency edges and all granted operations remain subject to review.

## Validation

Run `make test-tpkg-tools` and `make test-tpkg-tools-uefi` sequentially. Both
exercise persistent approval across reboot, signed and unsigned package
replacement, interrupted transactions and member-specific local releases.
The guest also exercises a live runit-supervised client's revocation,
concurrent clients binding permitted and unpermitted ports, scoped account
and compatibility access, and replacement of a DSO between launch and
`dlopen`. Use `test-tpkg-fences` for host-side transaction replay coverage
and `test-user-auth` for password and account-policy checks.
