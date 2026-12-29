// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include "worker.hpp"
#include <tunix/audio_protocol.h>
#include <tunix/eventfd.h>
#include <tunix/event_files.h>
#include <tunix/file_attributes.h>
#include <tunix/inotify.h>
#include <tunix/ioctl.h>
#include <tunix/jit.h>
#include <tunix/memfd.h>
#include <tunix/network_socket.hpp>
#include <tunix/render_image.h>
#include <tunix/service.h>
#include <tunix/vm.h>
#include <tunix/xattr.h>

namespace kernel::user::confinement {
namespace {
bool service(const Process& p, uint64_t operation, uint64_t command) {
    // Existing FD adapters have their own rights and revocation checks. A
    // private scope permits discovery without conferring a service role.
    if (operation == TU_SERVICE_BINDING || operation == TU_SERVICE_SELF)
        return true;
    if (operation == TU_SERVICE_QUERY)
        return allows(p, TU_ALLOW_SERVICES);
    // Only the offered render storage can attach. The display registry
    // checks the offer kind and the receiving process and image.
    if (operation == TU_SERVICE_DISPLAY_ATTACH)
        return allows(p, TU_ALLOW_RENDER);
    if (operation != TU_SERVICE_NETWORK_SOCKET)
        return false;
    using Control = ::network::socket::Control;
    if (command == unsigned(Control::resolver_start))
        return allows(p, TU_ALLOW_RESOLVE);
    if (command == unsigned(Control::families))
        return allows(p, TU_ALLOW_NETWORK) || allows(p, TU_ALLOW_RESOLVE);
    // Neither client bit authorizes provider selection or management.
    return false;
}
}

// A new syscall starts unavailable to confined processes. This dispatch
// check selects operations, never objects. The owning subsystem still checks
// every FD, directory, credential, provider generation and service role.
bool admit(const Process& p, const x86::InterruptFrame& frame) {
    const auto a = frame.rdi, b = frame.rsi;
    switch (frame.rax) {
    case TU_CONFINEMENT:
    case TU_CAP_ENTER:
    case TU_CAP_GETMODE:
    case TU_DEVICE_RIGHTS_GET:
    case TU_DEVICE_RIGHTS_LIMIT:
    case TU_PRCTL:
    case TU_ARCH_PRCTL:
    case TU_UNAME:
    case TU_PROCESS_QUERY:
    case TU_GETUID:
    case TU_GETEUID:
    case TU_GETGID:
    case TU_GETEGID:
    case TU_GETGROUPS:
    case TU_GETRESGID:
    case TU_GETRESUID:
    case TU_GETPID:
    case TU_GETTID:
    case TU_GETPPID:
    case TU_GETPGRP:
    case TU_CLOCK_REFERENCE:
    case TU_USAGE_QUERY:
    case TU_GETRLIMIT:
    case TU_SETRLIMIT:
    case TU_THREAD_SCHEDULE:
    case TU_THREAD_AFFINITY:
    case TU_FAIR_PRIORITY:
    case TU_EXIT_THREAD:
    case TU_EXIT_GROUP:
    case TU_WAITPID:
    case TU_WAITID:
        return true;
    case TU_GETPGID:
    case TU_GETSID:
        return !a || int32_t(a) == p.pid;
    case TU_KILL:
    case TU_SIGQUEUE:
        // The relationship index supplies the actual target reference.
        // Never admit a group or broadcast selector via the children bit.
        return int32_t(a) == p.pid || (int32_t(a) > 0 && allows(p, TU_ALLOW_SIGNAL_CHILDREN));
    case TU_TGKILL:
        return int32_t(a) == p.pid;
    case TU_FORK:
        return allows(p, TU_ALLOW_CHILDREN);
    case TU_CLONE:
        // pthreads share one policy. A distinct process may never retain a
        // mutable reference to a different process's address or FD table.
        return (a & TU_CLONE_THREAD) || (allows(p, TU_ALLOW_CHILDREN) &&
                                         !(a & (TU_CLONE_VM | TU_CLONE_FILES | TU_CLONE_NEWNS)));
    case TU_EXECVE:
        return allows(p, TU_ALLOW_EXEC | TU_ALLOW_PATHS);
    case TU_IMAGE_MAP:
        return p.domain || allows(p, TU_ALLOW_EXEC);
    case TU_FEXECVE:
        return allows(p, TU_ALLOW_EXEC);
    case TU_SERVICE_CONTROL:
        return service(p, a, b);
    case TU_SERVICE_CONNECT:
        if (int(a) == TU_AUDIO_SCOPE)
            return allows(p, TU_ALLOW_PLAYBACK);
        if (int(a) == TU_RENDER_SCOPE)
            return allows(p, TU_ALLOW_RENDER);
        return int(a) >= 0 && allows(p, TU_ALLOW_SERVICES);
    case TU_SERVICE_SCOPE:
    case TU_SERVICE_LISTEN:
    case TU_SERVICE_ACCEPT:
        return allows(p, TU_ALLOW_SERVICES);
    case TU_SOCKET:
        // Pathname access is checked when performing a local lookup, also
        // for sendto and datagram sockets received through another process.
        return int(a) == TU_AF_UNIX || allows(p, TU_ALLOW_NETWORK);
    case TU_SHMGET:
    case TU_SHMAT:
    case TU_SHMCTL:
    case TU_NAMED_MEMORY_OPEN:
    case TU_NAMED_MEMORY_UNLINK:
    case TU_MQ_OPEN:
    case TU_MQ_UNLINK:
    case TU_MSGGET:
    case TU_MSGCTL:
    case TU_MSGSND:
    case TU_MSGRCV:
    case TU_SEMGET:
    case TU_SEMCTL:
    case TU_SEMOP:
        return allows(p, TU_ALLOW_NAMED_IPC);
    case TU_IOCTL:
        // Limit generic ioctls to observation and already-delegated rendering.
        return b == TU_FIONREAD || b == TU_TCGETS || b == TU_TIOCGWINSZ ||
               b == TU_FS_IOC_GETFLAGS || b == TU_FS_IOC_GETVERSION ||
               ((b == TU_RENDER_DERIVE || b == TU_RENDER_DESCRIBE ||
                 b == TU_RENDER_DESCRIBE_IMAGE) && allows(p, TU_ALLOW_RENDER));

    // Process-local state, threads and VM. JIT policy also lives on the
    // address space, so dropping the bit blocks publication of old drafts.
    case TU_SIGACTION:
    case TU_SIGPROCMASK:
    case TU_SIGRETURN:
    case TU_SIGPENDING:
    case TU_SIGNALFD:
    case TU_SIGNALFD4:
    case TU_TIMERFD_CREATE:
    case TU_TIMERFD_GETTIME:
    case TU_TIMERFD_SETTIME:
    case TU_SIGTIMEDWAIT:
    case TU_SIGALTSTACK:
    case TU_SIGSUSPEND:
    case TU_PAUSE:
    case TU_THREAD_SIGNAL:
    case TU_THREAD_CANCEL:
    case TU_CANCEL_MODE:
    case TU_POSIX_TIMER:
    case TU_AIO:
    case TU_CALLBACK_EVENT:
    case TU_ROBUST_REGISTER:
    case TU_PRIORITY_MUTEX:
    case TU_ROBUST_UNLOCK:
    case TU_FUTEX:
    case TU_SET_TID_ADDRESS:
    case TU_CLOCK_GETTIME:
    case TU_CLOCK_GETRES:
    case TU_GETITIMER:
    case TU_SETITIMER:
    case TU_ALARM:
    case TU_NANOSLEEP:
    case TU_CLOCK_NANOSLEEP:
    case TU_YIELD:
    case TU_GETRANDOM:
    case TU_SHMDT:
    case TU_MADVISE:
    case TU_POSIX_MADVISE:
    case TU_JIT:
    case TU_MEMORY_LOCK:
    case TU_MSYNC:
    case TU_MREMAP:
    case TU_MINCORE:
    case TU_MMAP:
    case TU_MUNMAP:
    case TU_MPROTECT:
        return true;

    // Anonymous IPC and rights-bearing descriptors. Namespace operations
    // below apply the ambient-path ceiling at the VFS lookup boundary.
    case TU_MEMFD_CREATE:
    case TU_SHM_CREATE:
    case TU_SHM_ADD_SEALS:
    case TU_SHM_GET_SEALS:
    case TU_MQ_ATTR:
    case TU_MQ_NOTIFY:
    case TU_MQ_CLOSE:
    case TU_MQ_SEND:
    case TU_MQ_RECEIVE:
    case TU_LISTEN:
    case TU_ACCEPT:
    case TU_ACCEPT4:
    case TU_BIND:
    case TU_CONNECT:
    case TU_GETSOCKNAME:
    case TU_GETPEERNAME:
    case TU_SENDMSG:
    case TU_RECVMSG:
    case TU_SENDTO:
    case TU_RECVFROM:
    case TU_SOCKETPAIR:
    case TU_SHUTDOWN:
    case TU_GETSOCKOPT:
    case TU_SETSOCKOPT:
    case TU_CHANNEL_PAIR:
    case TU_PIPE:
    case TU_PIPE2:
    case TU_PPOLL:
    case TU_PSELECT:
    case TU_SELECT:
    case TU_POLL:
    case TU_EVENT_WAIT:
    case TU_EVENT_SET_CREATE:
    case TU_EVENT_SET_CONTROL:
    case TU_EVENT_SET_WAIT:
    case TU_EVENTFD:
    case TU_EVENTFD2:
    case TU_INOTIFY_INIT:
    case TU_INOTIFY_INIT1:
    case TU_INOTIFY_ADD_WATCH:
    case TU_INOTIFY_ADD_WATCH_AT:
    case TU_INOTIFY_RM_WATCH:
    case TU_XATTR:
    case TU_ACL_GET:
    case TU_ACL_SET:
    case TU_UMASK:
    case TU_FADVISE:
    case TU_PREAD:
    case TU_PWRITE:
    case TU_FSYNC:
    case TU_FDATASYNC:
    case TU_TRUNCATE:
    case TU_FTRUNCATE:
    case TU_FALLOCATE:
    case TU_MKFIFOAT:
    case TU_MKDIRAT:
    case TU_UNLINKAT:
    case TU_RENAMEAT:
    case TU_LINKAT:
    case TU_SYMLINKAT:
    case TU_READLINKAT:
    case TU_FCHMOD:
    case TU_FCHOWN:
    case TU_FCHMODAT:
    case TU_FCHOWNAT:
    case TU_UTIMENSAT:
    case TU_ACCESS:
    case TU_FACCESSAT:
    case TU_OPEN:
    case TU_OPENAT:
    case TU_STAT:
    case TU_STATFS:
    case TU_FSTATFS:
    case TU_FSTAT:
    case TU_FSTATAT:
    case TU_LSEEK:
    case TU_GETCWD:
    case TU_CHDIR:
    case TU_FCHDIR:
    case TU_GETDENTS:
    case TU_WRITE:
    case TU_READ:
    case TU_READV:
    case TU_WRITEV:
    case TU_PREADV:
    case TU_PWRITEV:
    case TU_CLOSE:
    case TU_CLOSE_RANGE:
    case TU_DUP:
    case TU_DUP2:
    case TU_FD_RIGHTS_GET:
    case TU_FD_RIGHTS_LIMIT:
    case TU_FCNTL:
    case TU_FLOCK:
        return true;
    default:
        return false;
    }
}
}
