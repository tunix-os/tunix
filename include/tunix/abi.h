// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

// Startup descriptor limit. RLIMIT_NOFILE governs live admission.
#define TU_OPEN_MAX 1024
// Stable size of the native C fd_set ABI.
#define TU_FDSET_MAX 1024

#define TU_LOCK_SH 1
#define TU_LOCK_EX 2
#define TU_LOCK_NB 4
#define TU_LOCK_UN 8
#include <stdint.h>
#include <stddef.h>

/* Tunix's own ABI uses the x86-64 Linux register convention: RAX selects
 * the operation; RDI, RSI, RDX, R10, R8, R9 carry arguments. The kernel
 * returns negative errno; libc translates this to -1 and thread-local errno. */
enum tunix_syscall {
    TU_GETRLIMIT = 97,
    TU_SETRLIMIT = 160,
    TU_TASK_USAGE = 541,
    TU_SERVICE_CONTROL = 542,
    TU_ACL_GET = 543,
    TU_ACL_SET = 544,
    TU_POWER_CONTROL = 545,
    TU_PROCESS_QUERY = 546,
    TU_SYSTEM_QUERY = 547,
    TU_USAGE_QUERY = 548,
    TU_CLOCK_REFERENCE = 549,
    TU_HARDWARE_QUERY = 550,
    TU_LOG_OPEN = 551,
    TU_NAMESPACE = 552,
    TU_MOUNT_CONTROL = 558,
    TU_LOGIN_CONTROL = 559,
    TU_STORAGE_CONTROL = 560,
    TU_SIGTIMEDWAIT = 562,
    TU_FEXECVE = 563,
    TU_THREAD_SIGNAL = 564,
    TU_EVENT_SET_CREATE = 565,
    TU_EVENT_SET_CONTROL = 566,
    TU_EVENT_SET_WAIT = 567,
    TU_SIGALTSTACK = 568,
    TU_CLOCK_NANOSLEEP = 569,
    TU_WAITID = 570,
    TU_THREAD_CANCEL = 571,
    TU_ROBUST_REGISTER = 572,
    TU_ROBUST_UNLOCK = 573,
    TU_FADVISE = 574,
    TU_POSIX_MADVISE = 575,
    TU_SIGQUEUE = 576,
    TU_MQ_NOTIFY = 577,
    TU_MQ_CLOSE = 578,
    TU_POSIX_TIMER = 579,
    TU_FALLOCATE = 580, /* fd, offset, length; reserves writable regular-file storage. */
    TU_MEMORY_LOCK = 581, /* operation, address/flags, length */
    TU_CALLBACK_EVENT = 582, /* Process-local SIGEV_THREAD token wait or wake. */
    TU_CANCEL_MODE = 583, /* Current task's nonreturning async cancellation entry, or zero. */
    TU_AIO = 584, /* Image-local POSIX asynchronous file requests. */
    TU_CAP_PROFILE = 587,
    TU_PRIORITY_MUTEX = 586, /* Priority-protect mutex ownership and ceiling changes. */
    TU_THREAD_SCHEDULE = 585, /* Generation-checked process-scoped scheduling. */
    TU_COMPATIBILITY = 553,
    TU_EVENT_WAIT = 554,
    TU_THREAD_AFFINITY = 555,
    TU_SYSCTL = 556,
    TU_IMAGE_MAP = 557, /* fd -> randomized, immutable-source ELF64 ET_DYN mapping. */
    TU_CLOCK_GETRES = 229,
    TU_READ = 0,
    TU_WRITE = 1,
    TU_OPEN = 2,
    TU_ACCESS = 21,
    TU_FACCESSAT = 269,
    TU_CLOSE = 3,
    TU_STAT = 4,
    TU_STATFS = 137,
    TU_FSTATFS = 138,
    TU_UNAME = 63,
    TU_FSTAT = 5,
    TU_LSEEK = 8,
    TU_POLL = 7,
    TU_PIPE = 22,
    TU_SELECT = 23,
    TU_SOCKET = 41,
    TU_CONNECT = 42,
    TU_ACCEPT = 43,
    TU_LISTEN = 50,
    TU_ACCEPT4 = 288,
    TU_BIND = 49,
    TU_GETSOCKNAME = 51,
    TU_GETPEERNAME = 52,
    TU_SETSOCKOPT = 54,
    TU_SOCKETPAIR = 53,
    TU_SENDTO = 44,
    TU_SENDMSG = 46,
    TU_RECVMSG = 47,
    TU_RECVFROM = 45,
    TU_SHUTDOWN = 48,
    TU_GETSOCKOPT = 55,
    TU_PIPE2 = 293,
    TU_CHANNEL_PAIR = 526,
    TU_SERVICE_SCOPE = 527,
    TU_SERVICE_LISTEN = 528,
    TU_SERVICE_CONNECT = 529,
    TU_SERVICE_ACCEPT = 530,
    TU_SHM_CREATE = 531,
    TU_SHM_ADD_SEALS = 532,
    TU_SHM_GET_SEALS = 533,
    TU_SEMGET = 64,
    TU_SEMOP = 65,
    TU_SEMCTL = 66,
    TU_MSGGET = 68,
    TU_MSGSND = 69,
    TU_MSGRCV = 70,
    TU_MSGCTL = 71,
    TU_MQ_OPEN = 534,
    TU_MQ_UNLINK = 535,
    TU_MQ_SEND = 536,
    TU_MQ_RECEIVE = 537,
    TU_MQ_ATTR = 538,
    TU_NAMED_MEMORY_OPEN = 539,
    TU_NAMED_MEMORY_UNLINK = 540,
    TU_FTRUNCATE = 77,
    TU_GETRANDOM = 318,
    TU_READV = 19,
    TU_WRITEV = 20,
    TU_PREADV = 295,
    TU_PWRITEV = 296,
    TU_PSELECT = 270,
    TU_PPOLL = 271,
    TU_PREAD = 17,
    TU_PWRITE = 18,
    TU_FSYNC = 74,
    TU_FLOCK = 73,
    TU_CLOSE_RANGE = 436,
    TU_FDATASYNC = 75,
    TU_MKFIFOAT = 561,
    TU_MKDIRAT = 258,
    TU_UNLINKAT = 263,
    TU_RENAMEAT = 264,
    TU_LINKAT = 265,
    TU_SYMLINKAT = 266,
    TU_READLINKAT = 267,
    TU_FCHMOD = 91,
    TU_FCHOWN = 93,
    TU_FCHMODAT = 268,
    TU_FCHOWNAT = 260,
    TU_UTIMENSAT = 280,
    TU_SHMGET = 29,
    TU_SHMAT = 30,
    TU_SHMCTL = 31,
    TU_SHMDT = 67,
    TU_UMASK = 95,
    TU_MSYNC = 26,
    TU_MMAP = 9,
    TU_MPROTECT = 10,
    TU_MUNMAP = 11,
    TU_SIGACTION = 13,
    TU_SIGPROCMASK = 14,
    TU_SIGRETURN = 15,
    TU_IOCTL = 16,
    TU_YIELD = 24,
    TU_PAUSE = 34,
    TU_SIGPENDING = 127,
    TU_SIGSUSPEND = 130,
    TU_DUP = 32,
    TU_DUP2 = 33,
    TU_NANOSLEEP = 35,
    TU_GETITIMER = 36,
    TU_ALARM = 37,
    TU_SETITIMER = 38,
    TU_GETPID = 39,
    TU_GETUID = 102,
    TU_GETGID = 104,
    TU_GETEUID = 107,
    TU_GETEGID = 108,
    TU_SETUID = 105,
    TU_SETGID = 106,
    TU_GETGROUPS = 115,
    TU_SETGROUPS = 116,
    TU_SETRESUID = 117,
    TU_GETRESUID = 118,
    TU_SETRESGID = 119,
    TU_GETRESGID = 120,
    TU_CLONE = 56,
    TU_FORK = 57,
    TU_EXECVE = 59,
    TU_EXIT_THREAD = 60,
    TU_WAITPID = 61,
    TU_KILL = 62,
    TU_FCNTL = 72,
    TU_GETCWD = 79,
    TU_CHDIR = 80,
    TU_FCHDIR = 81,
    TU_SETPGID = 109,
    TU_GETPPID = 110,
    TU_GETPGRP = 111,
    TU_SETSID = 112,
    TU_GETPGID = 121,
    TU_GETSID = 124,
    TU_PRCTL = 157,
    TU_ARCH_PRCTL = 158,
    TU_GETTID = 186,
    TU_FUTEX = 202,
    TU_CLOCK_SETTIME = 227,
    TU_CLOCK_GETTIME = 228,
    TU_SET_TID_ADDRESS = 218,
    TU_EXIT_GROUP = 231,
    TU_TGKILL = 234,
    TU_OPENAT = 257,
    TU_FSTATAT = 262,
    TU_GETDENTS = 518,
    TU_FD_RIGHTS_GET = 520,
    TU_FD_RIGHTS_LIMIT = 521,
    TU_CAP_ENTER = 522,
    TU_CAP_GETMODE = 523,
    TU_DEVICE_RIGHTS_GET = 524,
    TU_DEVICE_RIGHTS_LIMIT = 525,
    TU_IRQ_BIND = 512,
    TU_IRQ_WAIT = 513,
    TU_IRQ_ACK = 514,
    TU_IRQ_UNBIND = 515,
    TU_DEVICE_WRITE8 = 516,
    TU_DEVICE_READ8 = 517
};

enum tunix_errno {
    TU_EPERM = 1,
    TU_ENOENT = 2,
    TU_ESRCH = 3,
    TU_EINTR = 4,
    TU_EIO = 5,
    TU_ENXIO = 6,
    TU_EEXIST = 17,
    TU_ETXTBSY = 26,
    TU_EFBIG = 27,
    TU_EMLINK = 31,
    TU_EIDRM = 43,
    TU_ENOMSG = 42,
    TU_E2BIG = 7,
    TU_ENOEXEC = 8,
    TU_EBADF = 9,
    TU_ECHILD = 10,
    TU_EAGAIN = 11,
    TU_ENOMEM = 12,
    TU_EACCES = 13,
    TU_EFAULT = 14,
    TU_ENOTBLK = 15,
    TU_EBUSY = 16,
    TU_EXDEV = 18,
    TU_ENOTEMPTY = 39,
    TU_ENODEV = 19,
    TU_ENOTDIR = 20,
    TU_EISDIR = 21,
    TU_EINVAL = 22,
    TU_EMFILE = 24,
    TU_ENOTTY = 25,
    TU_ESPIPE = 29,
    TU_EPIPE = 32,
    TU_EDOM = 33,
    TU_EMSGSIZE = 90,
    TU_ENOTSOCK = 88,
    TU_ENOPROTOOPT = 92,
    TU_EPROTOTYPE = 91,
    TU_ENETDOWN = 100,
    TU_ENETRESET = 102,
    TU_ECONNABORTED = 103,
    TU_EPROTONOSUPPORT = 93,
    TU_EAFNOSUPPORT = 97,
    TU_EADDRINUSE = 98,
    TU_ENOBUFS = 105,
    TU_EADDRNOTAVAIL = 99,
    TU_ENETUNREACH = 101,
    TU_EHOSTUNREACH = 113,
    TU_EPROTO = 71,
    TU_ENOTCONN = 107,
    TU_ECONNRESET = 104,
    TU_EISCONN = 106,
    TU_EINPROGRESS = 115,
    TU_EDESTADDRREQ = 89,
    TU_ENOSPC = 28,
    TU_ECONNREFUSED = 111,
    TU_ENFILE = 23,
    TU_EROFS = 30,
    TU_EDEADLK = 35,
    TU_ENOLCK = 37,
    TU_ERANGE = 34,
    TU_EILSEQ = 84,
    TU_ENOSYS = 38,
    TU_ENOTSUP = 95,
    TU_EOVERFLOW = 75,
    TU_ENAMETOOLONG = 36,
    TU_ELOOP = 40,
    TU_ETIMEDOUT = 110,
    TU_EALREADY = 114,
    TU_ESTALE = 116,
    TU_ENODATA = 61,
    TU_ECANCELED = 125,
    TU_EOWNERDEAD = 130,
    TU_ENOTRECOVERABLE = 131
};

enum tunix_clone_flag {
    TU_CLONE_VM = 0x100,
    TU_CLONE_FILES = 0x400,
    TU_CLONE_SIGHAND = 0x800,
    TU_CLONE_THREAD = 0x10000,
    TU_CLONE_NEWNS = 0x20000,
    TU_CLONE_SETTLS = 0x80000,
    TU_CLONE_PARENT_SETTID = 0x100000,
    TU_CLONE_CHILD_CLEARTID = 0x200000,
    TU_CLONE_CHILD_SETTID = 0x1000000,
    TU_CLONE_SCHED = 0x2000000 /* Same-process clone with explicit scheduling. */
};

/* Libc can opt an interruptible call into deferred thread cancellation. */
#define TU_SYSCALL_CANCEL_POINT (1u << 30)

#define TU_FADV_NORMAL 0
#define TU_FADV_RANDOM 1
#define TU_FADV_SEQUENTIAL 2
#define TU_FADV_WILLNEED 3
#define TU_FADV_DONTNEED 4
#define TU_FADV_NOREUSE 5

enum { TU_MLOCK, TU_MUNLOCK, TU_MLOCKALL, TU_MUNLOCKALL };
#define TU_MCL_CURRENT 1
#define TU_MCL_FUTURE 2

enum {
    TU_WNOHANG = 1, TU_WUNTRACED = 2, TU_WEXITED = 4, TU_WCONTINUED = 8,
    TU_WNOWAIT = 0x01000000
};
enum { TU_P_ALL, TU_P_PID, TU_P_PGID };
enum { TU_CLD_EXITED = 1, TU_CLD_KILLED, TU_CLD_DUMPED, TU_CLD_TRAPPED,
       TU_CLD_STOPPED, TU_CLD_CONTINUED };

enum { TU_PROT_READ = 1, TU_PROT_WRITE = 2, TU_PROT_EXEC = 4 };

enum { TU_MAP_SHARED = 1, TU_MAP_PRIVATE = 2 };
#define TU_MAP_ANONYMOUS 0x20

enum { TU_SHM_SEAL_WRITE = 1, TU_SHM_SEAL_SEAL = 2 };

enum {
    TU_FUTEX_WAIT = 0,
    TU_FUTEX_WAKE = 1,
    TU_FUTEX_PRIVATE = 128,
    /* Tunix extension: timeout is an absolute CLOCK_MONOTONIC deadline. */
    TU_FUTEX_WAIT_MONOTONIC = 256,
    TU_FUTEX_WAIT64 = 258,
    TU_FUTEX_WAIT64_MONOTONIC = 259,
    TU_FUTEX_WAIT_REALTIME = 260,
    TU_FUTEX_WAIT64_REALTIME = 261
};

#define TU_TIMER_ABSTIME 1

enum { TU_UTIME_NOW = 1073741823, TU_UTIME_OMIT = 1073741822 };

enum {
    TU_CLOCK_REALTIME = 0,
    TU_CLOCK_MONOTONIC = 1,
    TU_CLOCK_PROCESS_CPUTIME = 2,
    TU_CLOCK_THREAD_CPUTIME = 3
};

/* Hardware enumeration common to every online CPU; not execution authorization. */
enum {
    TU_ARCH_WAIT_CAPS = 0x5100,
    TU_ARCH_WAIT_INFO = 0x5101,
    TU_ARCH_FUTEX_STATS = 0x5102,
    TU_ARCH_THREAD_STATS = 0x5103,
    TU_ARCH_WAKE_STATS = 0x5105,
    TU_ARCH_LAST_WAKE = 0x5106, // Current thread only, PERF_TESTS.

    TU_WAIT_MWAITX = 1,
    TU_WAIT_WAITPKG = 2
};

/* System-wide read-only diagnostics; unavailable without PERF_TESTS. */
/* Current-thread diagnostics, enabled only for SELF_TESTS/PERF_TESTS.
 * Scheduled wall time includes kernel/IRQ work and host vCPU descheduling;
 * it is not host CPU time, and excludes time on the guest's idle stack. */
struct tunix_thread_stats {
    uint32_t version, bytes;
    uint64_t scheduled_ns, dispatches, preemptions, migrations, parks;
};

/* Current-thread PERF_TESTS diagnostics. Notification to next dispatch includes
 * an on-stack park race; runnable time also includes creation/preemption. */
struct tunix_wake_interval {
    uint64_t notification_ns, dispatch_ns;
};

struct tunix_wake_stats {
    uint32_t version, bytes;
    uint64_t wake_samples, wake_ns, wake_max_ns;
    uint64_t runnable_samples, runnable_ns, runnable_max_ns, clock_regressions;
};

#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert(sizeof(tunix_wake_stats) == 64, "wake stats ABI");
#endif

struct tunix_futex_stats {
    uint64_t admissions, wake_calls, scanned, matched;
};

/* Versioned immutable topology/rate information; features enumerate CPUID only.
 * A zero rate means cross-CPU TSC qualification failed: do not use TSC deadlines. */
struct tunix_wait_info {
    uint32_t version, bytes;
    uint64_t features, tsc_hz;
    uint32_t cpus, reserved;
};

enum { TU_ARCH_SHSTK_STATUS = 0x5005, TU_SHSTK_ENABLED = 1 };

#define TU_SIG_BLOCK 0
#define TU_SIG_UNBLOCK 1
#define TU_SIG_SETMASK 2

enum { TU_BUS_ADRALN = 1, TU_BUS_ADRERR = 2, TU_BUS_OBJERR = 3 };
enum { TU_SEGV_MAPERR = 1, TU_SEGV_ACCERR = 2, TU_SEGV_PKERR = 4, TU_SEGV_CPERR = 10 };

enum tunix_signal {
    TU_SIGHUP = 1,
    TU_SIGINT = 2,
    TU_SIGQUIT = 3,
    TU_SIGILL = 4,
    TU_SIGTRAP = 5,
    TU_SIGABRT = 6,
    TU_SIGBUS = 7,
    TU_SIGFPE = 8,
    TU_SIGKILL = 9,
    TU_SIGUSR1 = 10,
    TU_SIGSEGV = 11,
    TU_SIGUSR2 = 12,
    TU_SIGPIPE = 13,
    TU_SIGALRM = 14,
    TU_SIGTERM = 15,
    TU_SIGCHLD = 17,
    TU_SIGCONT = 18,
    TU_SIGSTOP = 19,
    TU_SIGTSTP = 20,
    TU_SIGTTIN = 21,
    TU_SIGTTOU = 22,
    TU_SIGURG = 23,
    TU_SIGXCPU = 24,
    TU_SIGXFSZ = 25,
    TU_SIGWINCH = 28,
    TU_SIGRTMIN = 32,
    TU_SIGRTMAX = 64
};

#define TU_SA_NOCLDSTOP 1
#define TU_SA_NOCLDWAIT 2
#define TU_SA_SIGINFO 4
#define TU_SA_INFO_V2 8
#define TU_SA_ONSTACK 0x08000000
#define TU_SA_RESTART 0x10000000
#define TU_SA_NODEFER 0x40000000
#define TU_SA_RESETHAND 0x80000000u

#define TU_SI_KERNEL 128

struct tunix_sigaction {
    uint64_t handler; /* 0 = default, 1 = ignore; otherwise user code. */
    uint64_t flags, restorer, mask;
};

struct tunix_siginfo {
    int32_t signo, code, pid, status;
    union {
        uint64_t address; /* Fault signals. */
        uint64_t uid;     /* SIGCHLD, zero-extended. */
    };
};

/* New libc handlers request the extended form explicitly. The old prefix
 * stays available to existing raw signal-action and signal-wait callers. */
struct tunix_siginfo_v2 {
    struct tunix_siginfo base;
    uint32_t uid;
    int32_t overrun;
};

enum { TU_SS_ONSTACK = 1, TU_SS_DISABLE = 2, TU_MINSIGSTKSZ = 2048 };
struct tunix_sigstack {
    uintptr_t base;
    int32_t flags;
    uint32_t reserved;
    size_t size;
};

/* GPR layout matches InterruptFrame after CR2. Sigreturn checks/sanitizes
 * privilege-bearing fields. SIMD state stays in a protected kernel save. */
struct tunix_context {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rbx, rdx, rcx, rax;
    uint64_t vector, error, rip, cs, rflags, rsp, ss;
    uint64_t signal_mask;
};

struct tunix_signal_frame {
    uint64_t return_address;
    struct tunix_siginfo info;
    struct tunix_context context;
};

struct tunix_timespec {
    int64_t tv_sec, tv_nsec;
};

struct tunix_itimerspec {
    struct tunix_timespec it_interval, it_value;
};
enum { TU_TIMER_CREATE, TU_TIMER_DELETE, TU_TIMER_GET, TU_TIMER_SET, TU_TIMER_OVERRUN };

struct tunix_irq_event {
    uint64_t sequence;
    uint32_t source, reserved;
};

/* Bootstrap grants init this PIT capability (ports 0x40..0x43 and IRQ0's
 * firmware-resolved GSI). Active IRQ ownership never propagates through fork. */
enum { TU_DEVICE_PIT = 1 };

/* File status belongs to an open description; CLOEXEC belongs to each fd.
 * Unsupported creation/mutation flags fail explicitly on the bootstrap root. */
#define TU_O_EXEC 0x4000000 /* Execution-only descriptor, with stat/transfer. */
enum {
    TU_O_RDONLY = 0,
    TU_O_WRONLY = 1,
    TU_O_RDWR = 2,
    TU_O_ACCMODE = 3,
    TU_O_CREAT = 0x40,
    TU_O_EXCL = 0x80,
    TU_O_TRUNC = 0x200,
    TU_O_APPEND = 0x400,
    TU_O_NONBLOCK = 0x800,
    TU_O_DSYNC = 0x1000,
    TU_O_SYNC = 0x101000,
    TU_O_DIRECTORY = 0x10000,
    TU_O_NOFOLLOW = 0x20000,
    TU_O_NOCTTY = 0x100,
    TU_O_CLOEXEC = 0x80000,
    TU_O_IMAGE = 0x1000000,        /* Tunix immutable copied snapshot; read-only. */
    TU_O_IMAGE_SOURCE = 0x2000000, /* Immutable source lease for demand-paged loading. */
    TU_F_DUPFD = 0,
    TU_F_GETFD = 1,
    TU_F_SETFD = 2,
    TU_F_GETFL = 3,
    TU_F_SETFL = 4,
    TU_F_GETLK = 5,
    TU_F_SETLK = 6,
    TU_F_SETLKW = 7,
    TU_F_RDLCK = 0,
    TU_F_WRLCK = 1,
    TU_F_UNLCK = 2,
    TU_F_DUPFD_CLOEXEC = 1030,
    TU_F_SETPIPE_SZ = 1031,
    TU_F_GETPIPE_SZ = 1032,
    TU_AT_FDCWD = -100,
    TU_AT_REMOVEDIR = 0x200,
    TU_AT_SYMLINK_FOLLOW = 0x400,
    TU_AT_SYMLINK_NOFOLLOW = 0x100,
    TU_AT_EACCESS = 0x200,
    TU_SEEK_SET = 0,
    TU_SEEK_CUR = 1,
    TU_SEEK_END = 2,
    TU_S_IFMT = 0170000,
    TU_S_IFIFO = 0010000,
    TU_S_IFREG = 0100000,
    TU_S_IFDIR = 0040000,
    TU_S_IFCHR = 0020000,
    TU_S_IFBLK = 0060000,
    TU_S_IFLNK = 0120000,
    TU_S_IFSOCK = 0140000
};

/* Fixed-width tunix layout, not a claim of Linux struct/binary compatibility. */
/** Fixed native fcntl range record. Padding fields are ignored on input. */
struct tunix_flock {
    int16_t type, whence;
    uint32_t reserved;
    int64_t start, length;
    int32_t pid;
    uint32_t padding;
};

struct tunix_stat {
    uint64_t st_dev, st_ino, st_nlink, st_rdev;
    uint32_t st_mode, st_uid, st_gid, reserved;
    int64_t st_size, st_blksize, st_blocks;
    struct tunix_timespec st_atim, st_mtim, st_ctim;
};

/* Native filesystem ABI v2: rebuild applications using fixed directory records.
 * PATH_MAX includes the terminating NUL; NAME_MAX excludes it. */
#define TU_FS_ABI_VERSION 2
#define TU_PATH_MAX 4096
#define TU_NAME_MAX 255

/* Fixed-size records make checked directory copying atomic per entry. */
struct tunix_dirent {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type, reserved[5];
    char d_name[TU_NAME_MAX + 1];
};

enum {
    TU_NCCS = 12,
    TU_VEOF = 0,
    TU_VERASE = 1,
    TU_VKILL = 2,
    TU_VMIN = 3,
    TU_VTIME = 4,
    TU_VEOL = 5,
    TU_VINTR = 6,
    TU_VQUIT = 7,
    TU_VSUSP = 8,
    TU_VSTART = 9,
    TU_VSTOP = 10,
    TU_VLNEXT = 11,
    TU_ISIG = 1,
    TU_NOFLSH = 128,
    TU_TOSTOP = 256,
    TU_ICRNL = 0x100,
    TU_IGNBRK = 1,
    TU_BRKINT = 2,
    TU_IGNPAR = 4,
    TU_PARMRK = 8,
    TU_INPCK = 16,
    TU_ISTRIP = 32,
    TU_INLCR = 64,
    TU_IGNCR = 128,
    TU_IXON = 0x400,
    TU_IXANY = 0x800,
    TU_IXOFF = 0x1000,
    TU_OPOST = 1,
    TU_ONLCR = 4,
    TU_ICANON = 2,
    TU_ECHO = 8,
    TU_ECHOE = 16,
    TU_ECHOK = 32,
    TU_ECHONL = 64,
    TU_ECHOCTL = 0x200,
    TU_IEXTEN = 0x8000,
    TU_CSIZE = 0x30,
    TU_CS5 = 0,
    TU_CS6 = 0x10,
    TU_CS7 = 0x20,
    TU_CS8 = 0x30,
    TU_CSTOPB = 0x40,
    TU_CREAD = 0x80,
    TU_PARENB = 0x100,
    TU_PARODD = 0x200,
    TU_HUPCL = 0x400,
    TU_CLOCAL = 0x800,
    TU_TCGETS = 0x5401,
    TU_TCSETS = 0x5402,
    TU_TCSETSW = 0x5403,
    TU_TCSETSF = 0x5404,
    TU_TCFLSH = 0x540b,
    TU_TCDRAIN = 0x5470,
    TU_TCXONC = 0x540a,
    TU_TIOCSCTTY = 0x540e,
    TU_TIOCGPGRP = 0x540f,
    TU_TIOCSPGRP = 0x5410,
    TU_TIOCGSID = 0x5429,
    TU_TIOCGWINSZ = 0x5413,
    TU_TIOCSWINSZ = 0x5414,
    TU_TCSANOW = 0,
    TU_TCSADRAIN = 1,
    TU_TCSAFLUSH = 2,
    TU_TCIFLUSH = 0,
    TU_TCOFLUSH = 1,
    TU_TCIOFLUSH = 2
};

struct tunix_winsize {
    uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel;
};

/** Native virtual-console settings, copied through the admitted terminal RPC.
 * Speeds/framing are metadata; unsupported flags and VMIN/VTIME values are
 * rejected. See docs/terminal-userland.md for the implemented mode subset. */
struct tunix_termios {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_cc[TU_NCCS];
    uint32_t c_ispeed, c_ospeed;
};

/* Native descriptor authority is additional to open access mode. Reductions
 * apply to subsequent operation admission, not already-pinned operations. */
enum tunix_fd_right {
    TU_RIGHT_READ = 1ull << 0,
    TU_RIGHT_WRITE = 1ull << 1,
    TU_RIGHT_SEEK = 1ull << 2,
    TU_RIGHT_STAT = 1ull << 3,
    TU_RIGHT_IOCTL = 1ull << 4,
    TU_RIGHT_LOOKUP = 1ull << 5,
    TU_RIGHT_CHDIR = 1ull << 6,
    TU_RIGHT_READDIR = 1ull << 7,
    TU_RIGHT_SETFL = 1ull << 8,
    TU_RIGHT_POLL = 1ull << 9,
    TU_RIGHT_SOCKET_CONTROL = 1ull << 10,
    TU_RIGHT_TRANSFER = 1ull << 11,
    TU_RIGHT_MAP_READ = 1ull << 12,
    TU_RIGHT_MAP_WRITE = 1ull << 13,
    TU_RIGHT_SEAL = 1ull << 14,
    TU_RIGHT_CREATE = 1ull << 15,
    TU_RIGHT_UNLINK = 1ull << 16,
    TU_RIGHT_LINK = 1ull << 17,
    TU_RIGHT_RENAME = 1ull << 18,
    TU_RIGHT_METADATA = 1ull << 19,
    TU_RIGHT_SYNC = 1ull << 20,
    TU_RIGHT_PTY_PEER = 1ull << 21, // Grant/unlock or derive a PTY slave from its master.
    TU_RIGHT_LOCK = 1ull << 22,
    TU_RIGHT_EXEC = 1ull << 23,
    TU_RIGHT_ALL = (1ull << 24) - 1
};

#define TU_IOV_MAX 1024

struct tunix_iovec {
    uint64_t base, length;
};

struct tunix_msghdr {
    uint64_t name;
    uint32_t namelen, padding;
    uint64_t iov, iovlen, control, controllen;
    int32_t flags;
    uint32_t reserved;
};

struct tunix_cmsghdr {
    uint64_t length;
    int32_t level, type;
};

enum tunix_socket_constant {
    TU_MSG_CTRUNC = 8,
    TU_MSG_CMSG_CLOEXEC = 0x40000000,
    TU_MSG_PEEK = 2,
    TU_MSG_TRUNC = 32,
    TU_MSG_DONTWAIT = 64,
    TU_MSG_NOSIGNAL = 16384,
    TU_AF_UNIX = 1,
    TU_SOCK_STREAM = 1,
    TU_SOCK_DGRAM = 2,
    TU_SOCK_SEQPACKET = 5,
    TU_SOL_SOCKET = 1,
    TU_SO_TYPE = 3,
    TU_SO_ERROR = 4,
    TU_SO_SNDBUF = 7,
    TU_SO_RCVBUF = 8,
    TU_SO_PASSCRED = 16,
    TU_SO_PEERCRED = 17,
    TU_SCM_RIGHTS = 1,
    TU_SCM_CREDENTIALS = 2
};

#define TU_UNIX_PATH_MAX 108

struct tunix_ucred {
    int32_t pid;
    uint32_t uid, gid;
};

struct tunix_timeval {
    int64_t tv_sec, tv_usec;
};

struct tunix_itimerval {
    struct tunix_timeval it_interval, it_value;
};

struct tunix_pollfd {
    int32_t fd;
    int16_t events, revents;
};

enum tunix_poll_event {
    TU_POLLIN = 0x001,
    TU_POLLPRI = 0x002,
    TU_POLLOUT = 0x004,
    TU_POLLERR = 0x008,
    TU_POLLHUP = 0x010,
    TU_POLLNVAL = 0x020
};

struct tunix_mq_attr {
    int64_t mq_flags, mq_maxmsg, mq_msgsize, mq_curmsgs;
};

enum { TU_SIGEV_SIGNAL, TU_SIGEV_NONE, TU_SIGEV_THREAD };
struct tunix_sigevent {
    uint64_t value; /* SIGEV_THREAD carries a libc token, never a function address. */
    int32_t notify, signo;
};
enum { TU_CALLBACK_WAIT, TU_CALLBACK_WAKE };
#define TU_CALLBACK_WITHDRAWN (UINT64_C(1) << 62)

/* POSIX.1e draft ACL operations. With argument six set to TU_ACL_VECTOR,
 * arguments four and five select a bare entry array and its byte length.
 * GET returns the entry count and permits a null, zero-byte size query.
 * SET accepts a zero-byte array to clear an ACL and returns zero on success.
 * Argument six equal to zero selects the original fixed-layout envelope.
 */
enum {
    TU_ACL_ACCESS = 0, TU_ACL_DEFAULT = 1,
    TU_ACL_MAX = 64, TU_ACL_VECTOR = 1,
    TU_ACL_VECTOR_MAX = (65536 - 4) / 8 /* Linux serialized xattr geometry. */
};

struct tunix_acl_entry {
    uint32_t id;
    uint16_t tag, permissions;
};

struct tunix_acl {
    uint32_t count, reserved;
    struct tunix_acl_entry entries[TU_ACL_MAX];
};

enum { TU_PR_SET_NO_NEW_PRIVS = 38, TU_PR_GET_NO_NEW_PRIVS = 39 };
