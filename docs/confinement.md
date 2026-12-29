# Process confinement

Use `<tunix/confinement.h>` to reduce a worker's authority. Start by
choosing which objects it should keep, then choose the operations it can use
to acquire more. Pass a connected socket when a worker only needs one peer.

For a Linux x86-64 image, see [Confined Linux workers](linux-abi.md).
Select the ABI at worker creation. A Linux worker can acquire a subset of
the rights below, including private path lookup, cataloged exec and explicit
endpoint grants. Its descendants keep the ABI and the ceiling. Ordinary
Tunix exec never selects it from ELF contents.

| Mechanism | Purpose |
| --- | --- |
| [Capability profile](capability-profiles.md) | Gives an approved image specific additional grants. |
| Descriptor rights | Limit operations on an open object. Narrow a directory before passing it. |
| `tunix_cap_enter()` | Keeps the existing descriptor-oriented mode used by drivers. For example, a selected DNS provider remains usable. |
| `tunix_confine(mask)` | Permanently removes authorities across fork and exec. Each subsequent call may only remove more. |

## Running a command

`confine` closes every inherited descriptor above standard error, enters a
ceiling and executes the program. Use `--help` for the available restrictions.
Nested invocations intersect their policies. A [workload controller](workload-resources.md)
can independently limit the application and all its children.

```sh
confine --no-network --read-only-paths -- /usr/bin/example
workload run --memory-high 1G -- confine --no-jit --no-children -- /usr/bin/example
```

Standard streams, the environment, filesystem visibility and any permitted
broker services remain available. `--no-network` denies new Internet sockets
and DNS. A socket passed on stdin or received later is still an explicit
grant. Use `--no-fd-passing` to disable ancillary transfers. For a curated
file table, library set and private IPC names, use the worker API below.

## Entering a ceiling

Call `tunix_confine` with one application thread and exclusive ownership of
the address space and file table. Libc retires its idle pthread cleanup
helper. The kernel synchronizes entry against clone and exec. Other live
threads or shared state return `EBUSY`. Service roles, active profiles and
pending privileged launch contexts cannot enter.

Even `TU_ALLOW_ALL` forces no-new-privileges, clears device authority and
excludes credential changes, system administration, profile activation,
service supervision and hardware control. New system calls require explicit
review before confined use. `tunix_confinement_get` reports whether this
policy and the independent capability mode apply. Both must permit a request.

| `TU_ALLOW_` bit | Operation retained, subject to ordinary checks |
| --- | --- |
| `PATHS` | Ambient lookup in the current mount view. Without it, relative lookup still needs a directory FD, lookup rights and a confined path. |
| `MUTATE_PATHS` | Allow writes, metadata edits and namespace changes by ambient path. Also needs `PATHS`. With lookup alone, new ambient file and directory FDs carry no mutation rights. A separately delegated directory may still authorize writes beneath it. |
| `LOCAL_NAMES` | Unix socket pathname lookup needs `PATHS`. Binding also needs `MUTATE_PATHS`. |
| `NAMED_IPC` | POSIX named shared memory, message queues and System V IPC. |
| `PLAYBACK` | Open [playback streams](audio.md). Drop it with `confine --no-audio`. Confined clients cannot open microphones or change system mixing controls. |
| `NETWORK` | Create network sockets on the selected provider. |
| `RESOLVE` | Resolve names with that provider. Neither client permission allows changing providers or administering the network. |
| `SERVICES` | Use private service scopes and discovery. |
| `RENDER` | Connect to a render provider and map the transfer or coherent buffers it offers to this process image. Seat and scanout control stay separate. |
| `CHILDREN` | Fork or create a distinct process with private memory and descriptors. Pthreads inherit the same ceiling. |
| `SIGNAL_CHILDREN` | Use `kill` or `sigqueue` on one direct confined child by positive PID. Ordinary signal permissions still apply. |
| `DOMAIN_INFO` | List processes in this worker domain. Without a private domain, queries remain self-only. |
| `EXEC` | Execute by descriptor or load additional library images. Executing by path also needs `PATHS`. A worker retains the particular library sources its supervisor supplied. |
| `JIT` | Keep existing eligibility for [one-way publication](qt6.md). Dropping it also disables publishing drafts already held. |
| `SEND_FDS`, `RECEIVE_FDS` | Pass descriptor rights in each direction. Refused incoming rights produce `MSG_CTRUNC` while retaining the payload. |

A zero mask still supports threads, anonymous IPC, VM, timers, normal
descriptor I/O and [direct local streams](unix-direct.md). The ceiling leaves
existing object references, data mappings and completed code publications
intact. Close unwanted descriptors and discard unwanted mappings before
giving control to another component. Allowing ambient paths as UID 0 still
allows extensive file access. Run application workers under an ordinary UID.

## Starting an isolated worker

`tunix_worker_spawn` installs the ceiling, address space, mount view, private
IPC and selected file slots before the first instruction. It returns a
waitable PID. If preparation fails, it returns -1 with `errno` and no child
runs. As with ordinary exec, a later loader error is a child exit. Wait for
an application-level ready message before sending work.

| Input | Contract |
| --- | --- |
| Version and size | Set `TU_CONFINEMENT_VERSION` and `sizeof(struct tunix_worker)`. Zero reserved fields. |
| Executable | Open a native ELF file with `O_EXEC`. A static worker uses `interpreter = -1`. Scripts and set-ID transitions are outside this API. |
| Arguments | Supply stable `argv` and an explicit environment vector. NULL environment means empty. |
| Descriptors | List source, exact destination and an allowed subset of the source rights. The table starts empty, including 0–2. Transfer permission is mandatory. The worker may use anonymous socket pairs without introducing a queued descriptor cycle. |
| Directories | Include `TU_RIGHT_LOOKUP` for relative opens. Derived FDs inherit the directory's maximum rights. Include read or write explicitly. |
| Mounts | `TU_NS_CURRENT` (-1) snapshots the calling view. A supplied handle requires COPY and JOIN. The new view is detached from propagation. File contents remain shared. |
| Network | Retain the parent's exact provider incarnation only when granting networking or resolution. An existing socket is already a separate authority. |
| Hostname | Supply a local name of 1–64 printable, non-space ASCII bytes for `uname` and `gethostname`. NULL inherits the supervisor's label. This has no effect on service authority, DNS or the network provider. |
| Credentials | Inherit UID, GID, groups, limits and workload. The worker starts a new session with default signal handlers, no login ticket and no device or profile grants. |
| Nesting | A confined parent needs `CHILDREN` and `EXEC`, plus `SEND_FDS` to pass worker descriptors. It cannot restore a permission it has lost. |

For dynamic ELF, also supply an `O_EXEC` interpreter FD and an array of
`{absolute name, O_TUNIX_IMAGE_SOURCE fd, 0}` library records. The normal
loader's read-only, close-on-exec image-source open consults this immutable
set first. The broker may close its files after spawn. Ordinary path opens
remain subject to the ceiling. Replacing a pathname cannot redirect the
source. Each image still passes ELF, shadow stack and segment checks.

### Choosing a directory as the worker's root

Set `TU_WORKER_ROOT_FD` in `flags` and pass the directory FD in `mounts`.
Grant `TU_ALLOW_PATHS`. The directory becomes both `/` and the initial
working directory. A supervisor can keep the program and its libraries
outside this tree and supply them via the image grants above.

| Rule | Result |
| --- | --- |
| Admission | Choose a searchable directory in the caller's visible mount view. Detached, hidden and foreign paths are rejected. A userspace filesystem cannot supply the root anchor. |
| Rights | The source FD must have the rights the worker can derive via ambient lookup, including transfer. A worker without `TU_ALLOW_MUTATE_PATHS` may omit the mutation rights. |
| Lookup | Absolute symlinks restart at the selected root. `..` at the root stays there. A working directory moved outside the tree gives `EXDEV` on relative walks and `ENOENT` on `getcwd`. An absolute `chdir("/")` restores a reachable working directory. |
| Additional grants | An explicitly supplied external directory FD permits confined relative operations within its own rights. It cannot be made the working directory. File descriptions, device access and hard links need separate consideration when preparing the tree. |
| Nesting | A nested worker may inherit this root or select a visible directory beneath it. It cannot substitute another mount namespace. |

The [mount snapshot](mount-namespaces.md) retains descendant mounts and
their restrictions. Concurrent renames that change the set during preparation
can return `EAGAIN`. Files and subsequent changes to them remain shared.

### Native workers with a private runtime

Use `tunix_worker_view` to run a native program against a small read-only
directory tree. Pass `&view.base` with `base.size = sizeof(view)`,
`TU_WORKER_ROOT_FD | TU_WORKER_PRIVATE_VIEW` and an absolute `program`
name for the supplied executable. The kernel uses the native loader and ABI.

| Need | What to grant |
| --- | --- |
| Runtime files | Project selected directories by FD at existing mountpoints under the worker root. The supervisor's home and current directory stay outside unless explicitly delegated. |
| Working directory | Set an absolute `working_directory` resolved **after** projection, or leave it null for `/`. |
| Basic devices | `TU_WORKER_DEVICES` provides private device names for null, zero, random bytes and descriptor aliases. |
| Scratch files | Add `TU_WORKER_SCRATCH` and `TU_ALLOW_MUTATE_PATHS`. The worker gets its own pageable, noexec `/tmp`. An existing `/dev/shm` is never imported. |
| Communication | Pass connected descriptors with exact rights. Private native views reject `EXEC`, `LOCAL_NAMES` and socket-name redirects. DNS and new network sockets require their own grants. |

The [Firefox launcher](firefox.md#worker-authority) uses this interface for
Gecko child processes. It supplies one explicitly chosen program and a catalog
of loadable libraries, independently of writable scratch data.

### Isolation and lifetime

| Operation | Visibility |
| --- | --- |
| Ordinary fork | Shares the worker domain and its IPC names. The child inherits its parent's current restrictions. |
| A nested worker launch | Gets its own process index and IPC namespace. The supervisor retains ordinary wait authority. |
| Process observation | PIDs remain unique across the machine. `DOMAIN_INFO` enables worker-local enumeration. Without it, request a specific record for self. An outside parent appears as PID 0. |
| Named IPC | POSIX shared memory, named semaphores and queues, and System V IDs and keys are local. System and UID budgets still apply across domains. |
| Last member exit | Drops source leases and unlinks remaining names, even if a zombie is still observable. Mappings and open references keep their ordinary independent lifetimes. |

### Supervising child processes

Retain `TU_ALLOW_SIGNAL_CHILDREN` if a supervisor may need to terminate a
stalled worker. It can drop `TU_ALLOW_CHILDREN` after launch while retaining
signal and wait access to its existing children. A signal from outside a
worker's process domain carries sender PID 0. The sender's UID and ordinary
permission checks remain in effect.

The kernel takes a reference directly from the supervisor's child index.
Unrelated, reaped and unconfined targets give `EPERM`. This also excludes
broadcasts, group delivery and thread-directed signals to another process.
Capability mode remains self-only. Use `confine --no-child-signals` and
`--no-domain-info` to drop each permission separately.

For a complete example see `isolated_spawn` in `userspace/tests/credentials.cpp`
and the worker in `userspace/tests/worker.hpp`. The regression test uses two
workers with identical names, sparse descriptor destinations, an ordinary
shared library with a threaded constructor and an inherited broker stream.

A supervisor can start a worker with [application resource controls](workload-resources.md)
using `tunix_worker_spawn_limited`. Within a controlled application this
adds a job budget inside the application ceiling. `tunix_worker_spawn`
inherits the current account at either level. A new IPC namespace or
process view never resets the budget.
