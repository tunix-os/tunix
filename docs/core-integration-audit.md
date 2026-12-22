# Service ownership across fork, exec and restart {#core_integration_audit}

## Boundaries worth keeping

| Operation traced | Where the decision belongs | Where the work actually runs |
| --- | --- | --- |
| Login, account lookup and shell launch | The caller's mount namespace supplies public names. The signed account provider checks its canonical records. The kernel owns numeric credentials, controlling TTY and login identity. | An init-started worker closes the conversation, installs groups and all real/effective/saved IDs, and executes the shell. Regular file, terminal and network I/O proceeds independently of authentication. See `userspace/services/user/login.cpp` and `kernel/proc/credentials.cpp`. |
| Disk administration and ordinary reads | Init enrolls kernel grants. Storage policy limits operations. Account policy gets a kernel-made requester proof tied to the broker image. The kernel narrows extent, partition revision, descriptor rights and media ownership. | The issued FD goes directly to VFS/cache/block. An already issued descriptor retains its original grant across broker replacement. A mount needs a separate namespace capability. See `kernel/sys/storage.cpp`, `kernel/sys/mount.cpp` and `userspace/services/storage/runtime.cpp`. |
| PTY, input and network traffic | The kernel binds endpoints, validates descriptor rights, and handles withdrawal or provider loss. Input interpretation, line discipline, screen state and socket protocols belong to userspace. | Eligible libc calls use shared pages. Direct dispatch distinguishes an operation rejected before effects from an unknown completion. Network owner threads use bounded work turns and can migrate. NIC rings stay with the driver under its device grant. See `kernel/ipc/service_bindings.cpp`, `userspace/libc/service_dispatch.hpp` and `userspace/services/network/runtime/service.hpp`. |
| Package installation and SQLite WAL | An ordinary administration tool owns repository trust, conflict resolution and staged intent. Kernel VFS owns byte-range locks, shared mappings and filesystem synchronization. | SQLite and the installer use regular file operations. Readers and the single package writer have distinct access paths. Keep package policy in the tool. See `userspace/tools/tpkg/{main,transaction}.c` and `kernel/fs/record_locks.cpp`. |
| Portable libc functions and asynchronous signals | CPU and clock qualification belongs to the kernel. The image loader/libc can select an implementation once. Process timer expiry needs a kernel owner that can deliver a signal to a blocked process. | IFUNC memory routines use the admitted CPU features. Fast clocks read their qualified shared page with checked copy and fallback. ITIMER_REAL uses a per-process timer and disarms under its own control mutex. See `userspace/libc/{memory,fast_clock}.cpp` and `kernel/proc/interval_timer.cpp`. |

### Fork, exec and provider replacement

An ordinary fork inherits a weak network-provider identity and a filesystem
view. The child must enroll its own direct I/O bindings. A separate process
sharing the address space through CLONE_VM causes the parent bindings to be
retired before sharing. Threads within a process continue to use the shared
address space. Libc fork disables inherited loadable adapter registrations and
holds their code pins. Kernel revocation also covers programs that issue raw
syscalls. Credential changes govern future opens while existing file
descriptions retain their granted rights.

Provider restart updates the supervised discovery directory. Connections and
socket descriptions already bound to an incarnation keep that identity. A
storage data FD can remain useful after broker exit because its backing and
rights live in the kernel. A socket whose protocol owner died cannot continue
its TCP conversation. Both behaviors follow from resource ownership. See
`kernel/proc/userspace.cpp` (`create_child`, `execute_image`),
`kernel/ipc/services.cpp` (`replace_service_scope`), and
`userspace/libc/service_adapters.cpp`.
