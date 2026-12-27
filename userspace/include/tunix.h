// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/abi.h>
#include <tunix/file_range.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef int32_t pid_t;
typedef uint32_t uid_t;
typedef int64_t ssize_t;
typedef int64_t off_t;
typedef int64_t time_t;
typedef int64_t clock_t;
typedef uint64_t sigset_t;
typedef int32_t sig_atomic_t;

union sigval {
    int sival_int;
    void* sival_ptr;
};

typedef struct {
    int si_signo, si_code;
    pid_t si_pid;
    int si_status;
    union {
        void* si_addr;
        union sigval si_value;
    };
    uid_t si_uid;
    int si_overrun;
} siginfo_t;
typedef struct tunix_context ucontext_t;

typedef int clockid_t;

enum {
    CLOCK_REALTIME = TU_CLOCK_REALTIME,
    CLOCK_MONOTONIC = TU_CLOCK_MONOTONIC,
    CLOCK_PROCESS_CPUTIME_ID = TU_CLOCK_PROCESS_CPUTIME,
    CLOCK_THREAD_CPUTIME_ID = TU_CLOCK_THREAD_CPUTIME
};

struct timespec {
    int64_t tv_sec, tv_nsec;
};

struct sigaction {
    union {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, siginfo_t*, void*);
    };

    sigset_t sa_mask;
    int sa_flags;
};

#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SIG_ERR ((void (*)(int)) - 1)
#define errno (*__errno_location())
#define MAP_FAILED ((void*)-1)

#define SIGHUP 1
#define SIGINT 2
#define SIGQUIT 3
#define SIGILL 4
#define SIGTRAP 5
#define SIGABRT 6
#define SIGBUS 7
#define SEGV_MAPERR TU_SEGV_MAPERR
#define SEGV_ACCERR TU_SEGV_ACCERR
#define SEGV_PKERR TU_SEGV_PKERR
#define SEGV_CPERR TU_SEGV_CPERR
#define BUS_ADRALN TU_BUS_ADRALN
#define BUS_ADRERR TU_BUS_ADRERR
#define BUS_OBJERR TU_BUS_OBJERR
#define SIGFPE 8
#define SIGKILL 9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG 23
#define SIGXCPU TU_SIGXCPU
#define SIGXFSZ TU_SIGXFSZ
#define SIGWINCH 28

#define SIGRTMIN TU_SIGRTMIN
#define SIGRTMAX TU_SIGRTMAX
#define NSIG (TU_SIGRTMAX + 1)

/* POSIX feature probes inspect these constants in preprocessor expressions. */
#define SIG_BLOCK TU_SIG_BLOCK
#define SIG_UNBLOCK TU_SIG_UNBLOCK
#define SIG_SETMASK TU_SIG_SETMASK
#define SA_RESTART TU_SA_RESTART
#define SA_ONSTACK TU_SA_ONSTACK
#define SA_SIGINFO TU_SA_SIGINFO
#define SA_NODEFER TU_SA_NODEFER
#define SA_NOCLDSTOP TU_SA_NOCLDSTOP
#define SA_NOCLDWAIT TU_SA_NOCLDWAIT

enum {
    WNOHANG = TU_WNOHANG,
    WUNTRACED = TU_WUNTRACED,
    WSTOPPED = TU_WUNTRACED,
    WEXITED = TU_WEXITED,
    WCONTINUED = TU_WCONTINUED,
    WNOWAIT = TU_WNOWAIT,
    PROT_NONE = 0,
    PROT_READ = 1,
    PROT_WRITE = 2,
    PROT_EXEC = 4,
    MS_ASYNC = 1, MS_INVALIDATE = 2, MS_SYNC = 4,
    MAP_SHARED = TU_MAP_SHARED,
    MAP_PRIVATE = TU_MAP_PRIVATE,
    MAP_ANONYMOUS = TU_MAP_ANONYMOUS,
    EINVAL = TU_EINVAL,
    EDOM = TU_EDOM,
    EPERM = TU_EPERM,
    EIO = TU_EIO,
    ENXIO = TU_ENXIO,
    E2BIG = TU_E2BIG,
    EEXIST = TU_EEXIST,
    EXDEV = TU_EXDEV,
    ETXTBSY = TU_ETXTBSY,
    EFBIG = TU_EFBIG,
    EMLINK = TU_EMLINK,
    ENOTEMPTY = TU_ENOTEMPTY,
    EIDRM = TU_EIDRM,
    ENOMSG = TU_ENOMSG,
    ENOTSUP = TU_ENOTSUP,
    EOVERFLOW = TU_EOVERFLOW,
    ESTALE = TU_ESTALE,
    ENODATA = TU_ENODATA,
    EDEADLK = TU_EDEADLK,
    ENOLCK = TU_ENOLCK,
    ESRCH = TU_ESRCH,
    EINTR = TU_EINTR,
    EFAULT = TU_EFAULT, ENOTBLK = TU_ENOTBLK,
    ECHILD = TU_ECHILD,
    EAGAIN = TU_EAGAIN,
    ENOSYS = TU_ENOSYS,
    EBADF = TU_EBADF,
    EBUSY = TU_EBUSY,
    ENOENT = TU_ENOENT,
    ENODEV = TU_ENODEV,
    ENOEXEC = TU_ENOEXEC,
    ENOMEM = TU_ENOMEM,
    ETIMEDOUT = TU_ETIMEDOUT,
    EALREADY = TU_EALREADY,
    ECANCELED = TU_ECANCELED,
    EOWNERDEAD = TU_EOWNERDEAD,
    ENOTRECOVERABLE = TU_ENOTRECOVERABLE,
    F_GETFD = 1,
    F_SETFD = 2,
    FD_CLOEXEC = 1
};

#define SA_RESETHAND TU_SA_RESETHAND
#define WCOREDUMP(s) (((s) & 128) != 0)
#define WIFEXITED(s) (((s) & 127) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 255)
#define WIFSIGNALED(s) (((s) & 127) != 0 && ((s) & 127) != 127)
#define WTERMSIG(s) ((s) & 127)
#define WIFSTOPPED(s) (((s) & 255) == 127)
#define WSTOPSIG(s) (((s) >> 8) & 255)
#define WIFCONTINUED(s) ((s) == 0xffff)
int* __errno_location(void);
long tunix_syscall6(long, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
pid_t fork(void);
pid_t getpid(void);
pid_t getppid(void);
pid_t gettid(void);
pid_t wait(int*);
pid_t waitpid(pid_t, int*, int);
void _exit(int) __attribute__((noreturn));
void _Exit(int) __attribute__((noreturn));
void exit(int) __attribute__((noreturn));
int atexit(void (*)(void));
int execve(const char*, char* const[], char* const[]);
ssize_t write(int, const void*, size_t);
ssize_t read(int, void*, size_t);
int close(int);
#define CLOSE_RANGE_CLOEXEC TU_CLOSE_RANGE_CLOEXEC
/// Close an inclusive descriptor range, skipping unused slots.
/// CLOSE_RANGE_CLOEXEC marks the range without closing it. No other flags
/// are supported. Reversed bounds or unknown flags fail with EINVAL.
int close_range(unsigned first, unsigned last, int flags);
int pipe(int[2]);
int pipe2(int[2], int);
int dup(int);
int dup2(int, int);
int fcntl(int, int, ...);
typedef uint32_t mode_t;
mode_t umask(mode_t);
int ftruncate(int, off_t);
typedef uint32_t gid_t;
uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);
int setuid(uid_t);
int seteuid(uid_t);
int setgid(gid_t);
int setegid(gid_t);
int setresuid(uid_t, uid_t, uid_t);
int getresuid(uid_t*, uid_t*, uid_t*);
int setresgid(gid_t, gid_t, gid_t);
int getresgid(gid_t*, gid_t*, gid_t*);
int getgroups(int, gid_t*);
int setgroups(size_t, const gid_t*);
typedef uint64_t dev_t;
typedef uint64_t ino_t;
typedef uint64_t nlink_t;
typedef uint32_t tcflag_t;
typedef uint8_t cc_t;
typedef uint32_t speed_t;

struct stat {
    uint64_t st_dev, st_ino, st_nlink, st_rdev;
    uint32_t st_mode, st_uid, st_gid, reserved;
    int64_t st_size, st_blksize, st_blocks;
    struct timespec st_atim, st_mtim, st_ctim;
};

struct termios {
    tcflag_t c_iflag, c_oflag, c_cflag, c_lflag;
    cc_t c_cc[TU_NCCS];
    speed_t c_ispeed, c_ospeed;
};

struct dirent {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type, reserved[5];
    char d_name[TU_NAME_MAX + 1];
};
typedef struct tunix_directory DIR;

#define O_EXEC TU_O_EXEC
enum {
    O_RDONLY = TU_O_RDONLY,
    O_WRONLY = TU_O_WRONLY,
    O_RDWR = TU_O_RDWR,
    O_ACCMODE = TU_O_ACCMODE,
    O_CREAT = TU_O_CREAT,
    O_EXCL = TU_O_EXCL,
    O_TRUNC = TU_O_TRUNC,
    O_APPEND = TU_O_APPEND,
    O_NONBLOCK = TU_O_NONBLOCK,
    O_DSYNC = TU_O_DSYNC,
    O_SYNC = TU_O_SYNC,
    O_DIRECTORY = TU_O_DIRECTORY,
    O_NOFOLLOW = TU_O_NOFOLLOW,
    O_NOCTTY = TU_O_NOCTTY,
    O_TUNIX_IMAGE = TU_O_IMAGE,
    O_TUNIX_IMAGE_SOURCE = TU_O_IMAGE_SOURCE,
    O_CLOEXEC = TU_O_CLOEXEC,
    F_GETFL = TU_F_GETFL,
    F_SETFL = TU_F_SETFL,
    F_SETPIPE_SZ = TU_F_SETPIPE_SZ,
    F_GETPIPE_SZ = TU_F_GETPIPE_SZ,
    F_DUPFD = TU_F_DUPFD,
    F_DUPFD_CLOEXEC = TU_F_DUPFD_CLOEXEC,
    AT_FDCWD = TU_AT_FDCWD,
    AT_REMOVEDIR = TU_AT_REMOVEDIR,
    AT_SYMLINK_FOLLOW = TU_AT_SYMLINK_FOLLOW,
    UTIME_NOW = TU_UTIME_NOW,
    UTIME_OMIT = TU_UTIME_OMIT,
    AT_SYMLINK_NOFOLLOW = TU_AT_SYMLINK_NOFOLLOW,
    SEEK_SET = TU_SEEK_SET,
    SEEK_CUR = TU_SEEK_CUR,
    SEEK_END = TU_SEEK_END,
    S_IFMT = TU_S_IFMT,
    S_IFREG = TU_S_IFREG,
    S_IFDIR = TU_S_IFDIR,
    S_IFCHR = TU_S_IFCHR,
    S_IFLNK = TU_S_IFLNK,
    ELOOP = TU_ELOOP,
    DT_UNKNOWN = 0,
    DT_FIFO = 1,
    DT_BLK = 6,
    DT_SOCK = 12,
    DT_LNK = 10,
    DT_DIR = 4,
    DT_REG = 8,
    DT_CHR = 2,
    ENOTDIR = TU_ENOTDIR,
    EISDIR = TU_EISDIR,
    EROFS = TU_EROFS,
    ENOTTY = TU_ENOTTY,
    ESPIPE = TU_ESPIPE,
    EPIPE = TU_EPIPE,
    EMSGSIZE = TU_EMSGSIZE,
    ENOTSOCK = TU_ENOTSOCK,
    ENOPROTOOPT = TU_ENOPROTOOPT,
    EPROTOTYPE = TU_EPROTOTYPE,
    ENETDOWN = TU_ENETDOWN,
    ENETRESET = TU_ENETRESET,
    ECONNABORTED = TU_ECONNABORTED,
    EPROTONOSUPPORT = TU_EPROTONOSUPPORT,
    EAFNOSUPPORT = TU_EAFNOSUPPORT,
    EADDRINUSE = TU_EADDRINUSE,
    ENOBUFS = TU_ENOBUFS,
    EADDRNOTAVAIL = TU_EADDRNOTAVAIL,
    ENETUNREACH = TU_ENETUNREACH,
    EHOSTUNREACH = TU_EHOSTUNREACH,
    EPROTO = TU_EPROTO,
    ENOTCONN = TU_ENOTCONN,
    ECONNRESET = TU_ECONNRESET,
    EISCONN = TU_EISCONN,
    EINPROGRESS = TU_EINPROGRESS,
    EDESTADDRREQ = TU_EDESTADDRREQ,
    ENOSPC = TU_ENOSPC,
    ECONNREFUSED = TU_ECONNREFUSED,
    ENFILE = TU_ENFILE,
    ERANGE = TU_ERANGE,
    EILSEQ = TU_EILSEQ,
    EMFILE = TU_EMFILE,
    EACCES = TU_EACCES,
    ENAMETOOLONG = TU_ENAMETOOLONG,
    NCCS = TU_NCCS,
    VEOF = TU_VEOF,
    VERASE = TU_VERASE,
    VKILL = TU_VKILL,
    VMIN = TU_VMIN,
    VTIME = TU_VTIME,
    VEOL = TU_VEOL,
    ICRNL = TU_ICRNL,
    OPOST = TU_OPOST,
    ONLCR = TU_ONLCR,
    ICANON = TU_ICANON,
    ECHO = TU_ECHO,
    ECHOE = TU_ECHOE,
    ECHOK = TU_ECHOK,
    ECHONL = TU_ECHONL,
    TCSANOW = TU_TCSANOW,
    TCSADRAIN = TU_TCSADRAIN,
    TCSAFLUSH = TU_TCSAFLUSH,
    TCIFLUSH = TU_TCIFLUSH,
    TCOFLUSH = TU_TCOFLUSH,
    TCIOFLUSH = TU_TCIOFLUSH
};

#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define st_atime st_atim.tv_sec
#define st_mtime st_mtim.tv_sec
#define st_ctime st_ctim.tv_sec
int open(const char*, int, ...);
int openat(int, const char*, int, ...);
ssize_t pread(int, void*, size_t, off_t);
ssize_t pwrite(int, const void*, size_t, off_t);
/// Wait for all writable filesystems in this mount namespace. Errors are
/// available via tunix_sync(), which returns -1 and sets errno on failure.
void sync(void);
int tunix_sync(void);
/// Synchronize the referenced filesystem. Requires TU_RIGHT_SYNC on fd.
int syncfs(int fd);
int fsync(int);
int fdatasync(int);
int mkfifo(const char*, mode_t);
int mkfifoat(int, const char*, mode_t);
int mkdirat(int, const char*, mode_t);
int mkdir(const char*, mode_t);
int unlinkat(int, const char*, int);
int unlink(const char*);
int rmdir(const char*);
int renameat(int, const char*, int, const char*);
int rename(const char*, const char*);
int linkat(int, const char*, int, const char*, int);
int link(const char*, const char*);
int symlinkat(const char*, int, const char*);
int symlink(const char*, const char*);
ssize_t readlinkat(int, const char*, char*, size_t);
ssize_t readlink(const char*, char*, size_t);
int fchmod(int, mode_t);
int fchmodat(int, const char*, mode_t, int);
int chmod(const char*, mode_t);
int fchown(int, uid_t, gid_t);
int fchownat(int, const char*, uid_t, gid_t, int);
int chown(const char*, uid_t, gid_t);
int lchown(const char*, uid_t, gid_t);
int futimens(int, const struct timespec[2]);
int utimensat(int, const char*, const struct timespec[2], int);
int creat(const char*, mode_t);
int truncate(const char*, off_t);
int remove(const char*);
int stat(const char*, struct stat*);
int lstat(const char*, struct stat*);
int fstat(int, struct stat*);
int fstatat(int, const char*, struct stat*, int);
#define SEEK_DATA TU_SEEK_DATA
#define SEEK_HOLE TU_SEEK_HOLE
off_t lseek(int, off_t, int);
char* getcwd(char*, size_t);
int chdir(const char*);
int fchdir(int);
int ioctl(int, unsigned long, ...);
int isatty(int);
int tcgetattr(int, struct termios*);
int tcsetattr(int, int, const struct termios*);
/** Wait until previously accepted terminal output has reached the display sink. */
int tcdrain(int);
int tcsendbreak(int, int);
/** Console flow control is currently unsupported (ENOTSUP). */
int tcflow(int, int);
speed_t cfgetispeed(const struct termios*);
speed_t cfgetospeed(const struct termios*);
int cfsetispeed(struct termios*, speed_t);
int cfsetospeed(struct termios*, speed_t);
int cfsetspeed(struct termios*, speed_t);
/** Configure byte-transparent input/output; the caller applies with tcsetattr. */
void cfmakeraw(struct termios*);
int tcflush(int, int);
DIR* opendir(const char*);
struct dirent* readdir(DIR*);
int closedir(DIR*);
void rewinddir(DIR*);
int dirfd(DIR*);
int clock_gettime(clockid_t, struct timespec*);
int tunix_wait_capabilities(uint64_t*);
int nanosleep(const struct timespec*, struct timespec*);
int sched_yield(void);
pid_t getpgrp(void);
pid_t getpgid(pid_t);
int setpgid(pid_t, pid_t);
pid_t setsid(void);
pid_t getsid(pid_t);
pid_t tcgetpgrp(int);
int tcsetpgrp(int, pid_t);
pid_t tcgetsid(int);
int kill(pid_t, int);
int killpg(pid_t, int);
int tgkill(pid_t, pid_t, int);
int sigaction(int, const struct sigaction*, struct sigaction*);
int sigprocmask(int, const sigset_t*, sigset_t*);
int pthread_sigmask(int, const sigset_t*, sigset_t*);
int sigpending(sigset_t*);
int sigsuspend(const sigset_t*);
int pause(void);
int raise(int);
void (*signal(int, void (*)(int)))(int);
int sigemptyset(sigset_t*);
int sigfillset(sigset_t*);
int sigaddset(sigset_t*, int);
int sigdelset(sigset_t*, int);
int sigismember(const sigset_t*, int);
void* mmap(void*, size_t, int, int, int, off_t);
int munmap(void*, size_t);
int msync(void*, size_t, int);
int mprotect(void*, size_t, int);
int shadow_stack_status(uint64_t*); /* Always enabled for native tasks; no disable API. */
/* Clone callers supply an aligned stack and TLS {self pointer, errno}. */
int clone(int (*)(void*), void*, int, void*, pid_t*, void*, pid_t*);
int futex(uint32_t*, int, uint32_t, const struct timespec*);
long irq_bind(unsigned, unsigned);
int irq_wait(uint64_t, struct tunix_irq_event*);
int irq_ack(uint64_t, uint64_t);
int irq_unbind(uint64_t);
int device_write8(unsigned, unsigned, unsigned);
int device_read8(unsigned, unsigned);
size_t strlen(const char*);
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);
void* memmove(void*, const void*, size_t);
#ifdef __cplusplus
}
#endif
