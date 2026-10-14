#pragma once
#include <stdint.h>
#include <stddef.h>

/* Tunix's own ABI uses the x86-64 Linux register convention: RAX selects
 * the operation; RDI, RSI, RDX, R10, R8, R9 carry arguments. The kernel
 * returns negative errno; libc translates this to -1 and thread-local errno. */
enum tunix_syscall {
    TU_READ = 0,
    TU_WRITE = 1,
    TU_CLOSE = 3,
    TU_MMAP = 9,
    TU_MPROTECT = 10,
    TU_MUNMAP = 11,
    TU_SIGACTION = 13,
    TU_SIGPROCMASK = 14,
    TU_SIGRETURN = 15,
    TU_YIELD = 24,
    TU_PAUSE = 34,
    TU_SIGPENDING = 127,
    TU_SIGSUSPEND = 130,
    TU_DUP = 32,
    TU_DUP2 = 33,
    TU_NANOSLEEP = 35,
    TU_GETPID = 39,
    TU_CLONE = 56,
    TU_FORK = 57,
    TU_EXECVE = 59,
    TU_EXIT_THREAD = 60,
    TU_WAITPID = 61,
    TU_KILL = 62,
    TU_FCNTL = 72,
    TU_SETPGID = 109,
    TU_GETPPID = 110,
    TU_GETPGRP = 111,
    TU_GETPGID = 121,
    TU_ARCH_PRCTL = 158,
    TU_GETTID = 186,
    TU_FUTEX = 202,
    TU_SET_TID_ADDRESS = 218,
    TU_EXIT_GROUP = 231,
    TU_TGKILL = 234,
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
    TU_E2BIG = 7,
    TU_ENOEXEC = 8,
    TU_EBADF = 9,
    TU_ECHILD = 10,
    TU_EAGAIN = 11,
    TU_ENOMEM = 12,
    TU_EACCES = 13,
    TU_EFAULT = 14,
    TU_EBUSY = 16,
    TU_EINVAL = 22,
    TU_EMFILE = 24,
    TU_ENOSYS = 38,
    TU_ENAMETOOLONG = 36,
    TU_ETIMEDOUT = 110
};

enum tunix_clone_flag {
    TU_CLONE_VM = 0x100,
    TU_CLONE_FILES = 0x400,
    TU_CLONE_SIGHAND = 0x800,
    TU_CLONE_THREAD = 0x10000,
    TU_CLONE_SETTLS = 0x80000,
    TU_CLONE_PARENT_SETTID = 0x100000,
    TU_CLONE_CHILD_CLEARTID = 0x200000,
    TU_CLONE_CHILD_SETTID = 0x1000000
};

enum { TU_WNOHANG = 1, TU_WUNTRACED = 2, TU_WCONTINUED = 8 };

enum { TU_PROT_READ = 1, TU_PROT_WRITE = 2, TU_PROT_EXEC = 4 };

enum { TU_MAP_PRIVATE = 2, TU_MAP_ANONYMOUS = 0x20 };

enum { TU_FUTEX_WAIT = 0, TU_FUTEX_WAKE = 1, TU_FUTEX_PRIVATE = 128 };

enum { TU_SIG_BLOCK = 0, TU_SIG_UNBLOCK = 1, TU_SIG_SETMASK = 2 };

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
    TU_SIGWINCH = 28
};

enum {
    TU_SA_NOCLDSTOP = 1,
    TU_SA_NOCLDWAIT = 2,
    TU_SA_SIGINFO = 4,
    TU_SA_RESTART = 0x10000000,
    TU_SA_NODEFER = 0x40000000,
    TU_SA_RESETHAND = 0x80000000u
};

struct tunix_sigaction {
    uint64_t handler; /* 0 = default, 1 = ignore; otherwise user code. */
    uint64_t flags, restorer, mask;
};

struct tunix_siginfo {
    int32_t signo, code, pid, status;
    uint64_t address;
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

struct tunix_irq_event {
    uint64_t sequence;
    uint32_t source, reserved;
};

/* Bootstrap grants init this PIT capability (ports 0x40..0x43 and IRQ0's
 * firmware-resolved GSI). Active IRQ ownership never propagates through fork. */
enum { TU_DEVICE_PIT = 1 };
