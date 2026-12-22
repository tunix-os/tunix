# Process confinement

Use `<tunix/confinement.h>` to reduce a worker's authority. Start by
choosing which objects it should keep, then choose the operations it can use
to acquire more. Pass a connected socket when a worker only needs one peer.

| Mechanism | Purpose |
| --- | --- |
| [Capability profile](capability-profiles.md) | Gives an approved image specific additional grants. |
| Descriptor rights | Limit operations on an open object. Narrow a directory before passing it. |
| `tunix_cap_enter()` | Keeps the existing descriptor-oriented mode used by drivers. For example, a selected DNS provider remains usable. |
| `tunix_confine(mask)` | Permanently removes authorities across fork and exec. Each subsequent call may only remove more. |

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
| `LOCAL_NAMES` | Unix socket pathname lookup and binding. Also requires `PATHS`. |
| `NAMED_IPC` | POSIX named shared memory, message queues and System V IPC. |
| `NETWORK` | Create network sockets on the selected provider. |
| `RESOLVE` | Resolve names with that provider. Neither client permission allows changing providers or administering the network. |
| `SERVICES` | Use private service scopes and discovery. |
| `RENDER` | Request a render connection from the current provider. Seat control stays separate. |
| `CHILDREN` | Fork or create a distinct process with private memory and descriptors. Pthreads inherit the same ceiling. |
| `EXEC` | Execute by descriptor or load a library. Executing by path also needs `PATHS`. |
| `JIT` | Keep existing eligibility for [one-way publication](qt6.md). Dropping it also disables publishing drafts already held. |
| `SEND_FDS`, `RECEIVE_FDS` | Pass descriptor rights in each direction. Refused incoming rights produce `MSG_CTRUNC` while retaining the payload. |

A zero mask still supports threads, anonymous IPC, VM, timers, normal
descriptor I/O and [direct local streams](unix-direct.md). The ceiling leaves
existing object references, data mappings and completed code publications
intact. Close unwanted descriptors and discard unwanted mappings before
giving control to another component. Allowing ambient paths as UID 0 still
allows extensive file access. Run application workers under an ordinary UID.
