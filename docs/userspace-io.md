# Userspace file I/O and mount views

## Persistent filesystem ABI

Writable ext4, ext2 and FAT32 share the VFS open, read, write, seek, stat and
directory enumeration paths.

| Operation | libc interfaces |
| --- | --- |
| Create, update or size a file | `creat`, `pread`, `pwrite`, `truncate`, `ftruncate` |
| Synchronize contents | `fsync`, `fdatasync` |
| Edit the namespace | `mkdir`, `unlink`, `rmdir`, `rename`, `link`, `symlink`, `readlink` and the implemented `*at` variants |
| Set permissions, owner or timestamps | `chmod`, `fchmod`, `chown`, `fchown`, `utimensat`, `futimens` |
| Monitor files and directories | [inotify](fsnotify.md) through a pollable file descriptor, including confined registration relative to a directory |

FAT32 lacks persistent POSIX ownership, mode bits and links. Operations it
cannot represent return `ENOTSUP`.

Ext2 and ext4 access/default ACLs, bounded POSIX.1e-style libc tools, nosuid/no_new_privs,
set-ID exec, auxv identity and secure_getenv are described in
[writable filesystems](writable-filesystems.md), including locking, dirty-media
refusal and limits. These APIs do not claim full POSIX or Linux compatibility.

## POSIX asynchronous file I/O

For regular files, libc submits a snapshot of each request to kernel VFS workers.
The kernel pins the open description after checking its rights. Closing or
reusing the descriptor cannot redirect an accepted operation. Keep the control
block and buffer valid until completion. Collect each result once with
`aio_return`. Fork starts with an empty request index. Exec and final exit
cancel queued requests and drain executing transfers before releasing the image.

Positioned requests can run concurrently. Appends and sync requests form
ordered fences on the same open description, including aliases from dup or fork.
`aio_suspend` parks on the specified requests. List submission reserves all
result identities before publishing any member. Request and waiter storage
grow against the kernel metadata budget. Worker concurrency follows online CPU
count. Tunix accepts a request priority delta of zero.

## Native mount namespace descriptors

`<tunix/mount_namespace.h>` provides current-view handles, cloning, entry, query
and capability attenuation. `TU_NS_INSPECT`, `TU_NS_COPY` and `TU_NS_JOIN` are
independent rights; namespace IDs alone confer none. Handles are mandatory
CLOEXEC and transferable with SCM_RIGHTS. Derived handles preserve both native
rights and outer FD restrictions. No handle in this API grants mount-management
or storage authority. Confined processes cannot create/enter views.

Entry restores the handle's captured root/cwd attachment identities, preserving
the caller's umask and credentials. Detached/foreign captured attachments fail
with EXDEV. Previously opened directories stay usable in their original tree;
getcwd reports ENOENT when that location is outside the selected view. Absolute
paths use the selected root. Namespace membership survives fork and exec.

`unshare(CLONE_NEWNS)`, `setns(fd, 0/CLONE_NEWNS)` and process
`clone(CLONE_NEWNS)` form the supported Linux-style subset (not POSIX APIs).
Native threads share one process-wide view. Entry requires one actual kernel
task, including libc's hidden helper and retiring tasks. Libc quiesces its helper
before entry and recreates it lazily; application siblings cause EBUSY. Unsupported
CLONE_FS/per-thread combinations fail explicitly. Copy preserves shared/slave
relationships; `TU_NS_ISOLATE` requests a private cloned tree.

The additional native porting helpers and their limits are described in
[libc primitives and utilities](libc-primitives.md). They include long options,
pathname expansion, canonical paths, directory sorting and configuration queries.
