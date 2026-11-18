# POSIX-oriented process spawning

`<spawn.h>` provides `posix_spawn`/`posix_spawnp`, ordered file actions and process
attributes. Functions return error numbers directly and preserve the caller's
errno. On success the optional PID output identifies a normal waitable child.

The implementation uses existing COW fork and exec; it introduces no vfork or
CLONE_VM behavior. Existing namespace membership, credential rules, capability
ceilings and signed-role fork restrictions continue to apply. The libc fork
lifecycle runs, including registered atfork callbacks. This is permitted but
applications should not depend on callbacks being run by portable spawn code.

## File actions and attributes

Initialize and destroy action/attribute objects; action objects own copied path
strings and must not be shallow-copied. Close, dup2 and open actions run in insertion order.
The first 32 fit inline. Longer lists grow on demand. Descriptors use the native 0–1023 range. Same-FD
`adddup2` clears CLOEXEC as required. Each action has normal VFS authority checks.
Objects and their input arrays must remain stable throughout the call.

Supported attributes are RESETIDS, SETPGROUP, SETSIGDEF and SETSIGMASK, with
getters/setters. Scheduler attributes are not implemented; their flags are
rejected with ENOTSUP. Unsupported operations are not silently ignored.
`posix_spawnp` snapshots the parent's PATH (default `/bin`) and executes with the
supplied environment. Empty PATH components refer to the current directory.
Unlike execvp, spawnp does not fall back to a shell for ENOEXEC.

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
