#pragma once
#include <tunix/abi.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef int32_t pid_t;
typedef int64_t ssize_t;
typedef int64_t off_t;
typedef uint64_t sigset_t;
typedef int32_t sig_atomic_t;

typedef struct {
    int si_signo, si_code;
    pid_t si_pid;
    int si_status;
    void* si_addr;
} siginfo_t;
typedef struct tunix_context ucontext_t;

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

enum {
    SIGCHLD = TU_SIGCHLD,
    SIGKILL = TU_SIGKILL,
    SIGSTOP = TU_SIGSTOP,
    SIGCONT = TU_SIGCONT,
    SIGTERM = TU_SIGTERM,
    SIGSEGV = TU_SIGSEGV,
    SIGILL = TU_SIGILL,
    SIGFPE = TU_SIGFPE,
    SIGUSR1 = TU_SIGUSR1,
    SIGUSR2 = TU_SIGUSR2,
    SIG_BLOCK = TU_SIG_BLOCK,
    SIG_UNBLOCK = TU_SIG_UNBLOCK,
    SIG_SETMASK = TU_SIG_SETMASK,
    SA_RESTART = TU_SA_RESTART,
    SA_SIGINFO = TU_SA_SIGINFO,
    SA_NODEFER = TU_SA_NODEFER,
    SA_NOCLDSTOP = TU_SA_NOCLDSTOP,
    SA_NOCLDWAIT = TU_SA_NOCLDWAIT,
    WNOHANG = TU_WNOHANG,
    WUNTRACED = TU_WUNTRACED,
    WCONTINUED = TU_WCONTINUED,
    PROT_NONE = 0,
    PROT_READ = 1,
    PROT_WRITE = 2,
    PROT_EXEC = 4,
    MAP_PRIVATE = TU_MAP_PRIVATE,
    MAP_ANONYMOUS = TU_MAP_ANONYMOUS,
    EINVAL = TU_EINVAL,
    EINTR = TU_EINTR,
    EFAULT = TU_EFAULT,
    ECHILD = TU_ECHILD,
    EAGAIN = TU_EAGAIN,
    ENOSYS = TU_ENOSYS,
    EBADF = TU_EBADF,
    EBUSY = TU_EBUSY,
    ENOENT = TU_ENOENT,
    ENOMEM = TU_ENOMEM,
    ETIMEDOUT = TU_ETIMEDOUT,
    F_GETFD = 1,
    F_SETFD = 2,
    FD_CLOEXEC = 1
};

#define SA_RESETHAND TU_SA_RESETHAND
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
int dup(int);
int dup2(int, int);
int fcntl(int, int, ...);
int nanosleep(const struct timespec*, struct timespec*);
int sched_yield(void);
pid_t getpgrp(void);
pid_t getpgid(pid_t);
int setpgid(pid_t, pid_t);
int kill(pid_t, int);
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
int mprotect(void*, size_t, int);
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
