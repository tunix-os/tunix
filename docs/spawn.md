# POSIX-oriented process spawning

`<spawn.h>` provides `posix_spawn`/`posix_spawnp`, ordered file actions and process
attributes. Functions return error numbers directly and preserve the caller's
errno. On success the optional PID output identifies a normal waitable child.

The implementation uses existing COW fork and exec; it introduces no vfork or
CLONE_VM behavior. Existing namespace membership, credential rules, capability
ceilings and signed-role fork restrictions continue to apply. The libc fork
lifecycle runs, including registered atfork callbacks. This is permitted but
applications should not depend on callbacks being run by portable spawn code.

For a worker that must start with an empty descriptor table, private IPC
and a preinstalled policy, use [confined spawn](confinement.md).

## File actions and attributes

| Input | Semantics |
| --- | --- |
| Action and attribute objects | Initialize and destroy them. Actions own copied path strings and cannot be shallow-copied. Keep objects and input arrays stable during the call. The first 32 actions fit inline and longer lists grow on demand. |
| File actions | Close, dup2, open, chdir and fchdir run in insertion order with normal VFS checks. A relative open uses the working directory left by earlier actions. FD numbers must be nonnegative and allocation is subject to the open-file limit. Same-FD `adddup2` clears CLOEXEC. |
| `POSIX_SPAWN_SETSCHEDULER` | Set policy and priority together before resetting IDs, setting the process group or changing signal dispositions. |
| `POSIX_SPAWN_SETSCHEDPARAM` alone | Set priority under the inherited policy. SCHED_OTHER requires zero. FIFO and RR use native real-time ranges and kernel permission checks. Unknown flags return `ENOTSUP`. |
| `posix_spawnp` | Search a snapshot of the parent's PATH (default `/bin`) and pass the supplied environment to exec. An empty component denotes the current directory. `ENOEXEC` is reported without a shell fallback. |

### Child setup and error reporting

Signals are masked through creation and setup; the child resets caught handlers
before installing its requested mask. File actions follow attribute setup. A
private CLOEXEC pipe reports child setup/exec errors; its writer is allocated
outside every action's source/destination set. Successful exec closes it. Failed
children are reaped before returning an error. A child killed during setup may
still be reported as a successfully created, waitable child; a successful spawn
return is not proof the application has reached main.

`make test-userspace` verifies PATH/environment, ordered actions, process group,
signal mask, direct error return, preserved errno and failed-child cleanup. These
APIs add source compatibility, not a Linux/BSD binary syscall ABI.
