# Capability profiles {#capability_profiles}

A capability profile lets an administrator give a particular executable a scoped
operation when a particular UID launches it. Ordinary exec uses the normal UID,
descriptor and namespace rules. Profiles apply to disk programs, including
runit daemons and locally built binaries. Kernel-signed Tunix services retain
their existing launch and hardware policies. To reduce a worker's authority,
see [process confinement](confinement.md).

## Local enrollment

For a root-operated supervisor, create a dedicated [system account](multi-user.md)
and use its actual UID and GID when approving the daemon's IPv4 and IPv6
port 22 grants.

```sh
useradd -r listener
capctl create listener /usr/bin/example-listener
capctl stage listener 0 "$(id -u listener)" "$(id -g listener)" 4 22 tcp6/22 -- --foreground
capctl show listener
capctl verify listener
capctl approve listener 17
```

Read the `stage` arguments in this example as follows.

| Arguments | Meaning |
| --- | --- |
| `listener 0` | Profile name and permitted launcher UID (root here). |
| `id -u listener`, `id -g listener` | Resolve the system account's numeric credentials at staging time. Its UID and GID can differ. |
| `4 22 tcp6/22` | Grant TCP bind on port 22 for IPv4 and IPv6. |
| `-- --foreground` | Fix the daemon's arguments at staging time. The administrator's shell performs any expansions. |

Before `--`, an absolute module path admits a late-loaded DSO and its dependencies.
Approve the generation printed by `stage` in place of `17`. Staging again
retires the earlier candidate. `capctl edit NAME /ENTRY` changes the draft.
The approved generation continues serving clients until approval of its replacement or disable.

A runit run script can consist of:

```sh
#!/bin/sh
exec /usr/bin/profile-run listener
```

Any authorized launcher can call `profile-run` by name, including outside runit.
The kernel resolves the approved executable and applies these rules at secure exec.

| Launch check or process attribute | Rule |
| --- | --- |
| Caller | Check real and effective UID, mount namespace, signed-role state and no-new-privileges state. |
| Credentials | Install the configured real, effective and saved UID/GID. Clear supplementary groups. |
| Initial process state | Supply an empty environment and reset the working directory and umask. |
| Open descriptors | Keep descriptors 0–2 for supervised I/O. Close higher descriptors. |

## Scope and lifetime

| Grant at staging | Use |
| --- | --- |
| `4 PORT` or `6 PORT` | First privileged TCP bind. Additional grants use `tcp4/PORT` or `tcp6/PORT`. Ports are 1–1023. |
| `none 0` | Omit the initial TCP grant. |
| `compat-view` | Request an isolated compatibility view using `tunix_namespace_compat(TU_CAP_PROFILE_SCOPE)`. Ordinary namespace attachment, entry and retention rules apply. |
| `remote-auth` | Connect to the signed account provider using `tunix_service_connect(TU_CAP_PROFILE_SCOPE, "users", O_NONBLOCK \| O_CLOEXEC)`. Password verification returns an account description. A session monitor can also request a one-use credential decision for its own process and image. |
| `session-listener` | Fork one child eligible to launch the reviewed `NAME-session` monitor generation. Its launcher UID must match the listener’s run UID. |
| `session-monitor` | Launch through a listener handoff. With `remote-auth`, fork a session under the nonroot identity admitted by the signed account provider. |
| `jit-code` | Allocate and publish private code through `<tunix/jit.h>`. |

### Generating executable code

An administrator can include `jit-code` before `--` or in the package's
`grants` list. It allows the [native JIT API](process-address-space.md#generated-code)
for one approved image and effective UID. The kernel checks the grant on
allocation and again at publication. Disabling the profile prevents new
publication, including drafts already under construction.

**Trust the compiler and the input it accepts.** A generated function can use
the full authority of its process. Hashes authenticate the engine and its
libraries, but say nothing about dynamically compiled instructions. Leave
this grant out of profiles that can use an interpreter.

### What survives a lifecycle change?

| Event | Result |
| --- | --- |
| Create a thread | Threads in the profiled process share grants. A separate process cannot clone the granted address space or share its FD table. |
| Ordinary fork or exec | Drop the profile. Even an inherited remote-auth FD checks the owning process, image and effective UID on I/O. |
| Provider restart | Operations select the exact provider incarnation captured at exec. Restart the profiled client to select the replacement. |
| `capctl disable NAME` | Withdraw authority for future operations. Bound sockets, created namespace views and admitted requests retain their normal lifetimes. The process keeps its Unix credentials. |
| Reconcile policy | An identical `capctl sync` preserves active clients. PID 1 reconciles the database before login and runit on disk boot. `capctl status` lists approved, live and staged generation IDs. |

### Remote login handoff

1. The listener handoff pins the listener and monitor generations. Its fork child must securely exec the exact approved monitor before using the handoff.
2. The signed account provider checks its normal password, aging, revision and rate policies. It binds its decision to the monitor process and image. The kernel copies the complete group vector before publishing the one-use authorization.
3. The monitor has 30 seconds to redeem the decision. The kernel rechecks provider identity and revocation, charges the child task to its new UID and consumes the decision at child publication. It then releases the monitor's group reference.
4. The shell receives the authenticated UID, GID, supplementary groups, login name and ordinary descriptor authority. The session allocates its PTY after the transition so the terminal belongs to that user. See [OpenSSH](openssh.md).

## Executable identity

| When | What the kernel or staging tool verifies |
| --- | --- |
| Stage the profile | Hash the executable, `PT_INTERP`, transitive `DT_NEEDED` libraries and explicitly admitted modules with SHA-256. Read each through an immutable image-source FD. |
| Exec or map a DSO | Authenticate the source lease used for execution. A later pathname replacement cannot change those bytes. Cache the digest for the lifetime of the shared source. |
| Create executable mappings | Admit approved ELF segments and ordinary kernel-supplied userspace helpers. Refuse executable anonymous, shared-memory and raw file mappings through mmap and mprotect. The optional JIT operation has a separate admission check. |

Review interpreters, configuration and input handling when granting authority.
The digest identifies the program bytes. It leaves the choice of what those
bytes may do with a grant to the administrator.

## Package and local releases

The tpkg WAL database stores reviewed generations, members, acquisition
provenance and approvals. A recipe can include a `capability_profiles` array.
This example assumes UID and GID 250 are reserved for the listener on the target.

```json
{"name":"listener","entry":"/usr/bin/example-listener","launcher_uid":0,"uid":250,"gid":250,"family":4,"port":22}
```

Optional arrays `modules`, `grants` and `arguments` supply explicit DSO paths,
additional grant names and fixed arguments respectively. Use numeric family and
port zero for a declaration that needs only service access.

| Origin or change | Approval procedure |
| --- | --- |
| Installed package | `capctl stage-package listener example-package` reads the declaration from the installed manifest. Review and approve the exact generation. |
| Package upgrade | tpkg withdraws affected live profiles, replays file updates and checks the new inventory and actual dependency closure. Automatic renewal requires the same package, verified repository signer, unchanged declaration and admitted member paths. |
| New dependency path, changed declaration, removal or signer change | Administrator review is required. Unsigned and image-seeded packages use exact digest pins. |
| Local executable or DSO changes | Restage the profile, or enroll a member-specific Ed25519 key with `capctl trust-member NAME /PATH PUBLIC.pem` and import a signed replacement. |

`capctl import-release NAME /PATH SIGNATURE` verifies a detached 64-byte
signature over these five UTF-8/ASCII lines in order. Include a final LF.

```text
tunix-cap-release-v1
<profile name>
<decimal active generation ID>
<absolute member path>
<lowercase SHA-256 hex digest of the replacement>
```

Binding the signature to the generation prevents replay after replacement.
The key applies only to that member. Other members, dependency edges and
granted operations remain subject to review.

## Validation

Run `make test-tpkg-tools` and `make test-tpkg-tools-uefi` sequentially. Both
exercise persistent approval across reboot, signed and unsigned package
replacement, interrupted transactions and member-specific local releases.
The guest also exercises a live runit-supervised client's revocation,
concurrent clients binding permitted and unpermitted ports, scoped account
and compatibility access, and replacement of a DSO between launch and
`dlopen`. Use `test-tpkg-fences` for host-side transaction replay coverage
and `test-user-auth` for password and account-policy checks.
