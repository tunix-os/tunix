// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Linux ABI exercise for both the --external entry point and --ipc domains.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(predicate)                                                                           \
    do {                                                                                           \
        if (!(predicate)) {                                                                        \
            fprintf(stderr, "Linux IPC failed line %d (%s), errno %d\n", __LINE__, #predicate,     \
                    errno);                                                                        \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

// Same negative control as the native CET fixture. Run only in a new
// child. The expected fault is a CPU return mismatch, not a page fault.
extern void mismatched_return(void);
__asm__(".text\n"
        "mismatched_return:\n"
        "xorq $8, (%rsp)\n"
        "ret\n");

static void fault(int signo, siginfo_t* info, void* context) {
    (void)context;
    _exit(signo == SIGSEGV && info->si_code == SEGV_CPERR ? 42 : 1);
}

// Force delivery in the small interval after a handler's RET but before
// rt_sigreturn. Both kernel snapshots have the same SSP, yet both must
// survive. A raw restorer cannot call C or push anything on the user stack.
#define STRING_(x) #x
#define STRING(x) STRING_(x)
extern void interrupted_return(void);
// clang-format off
__asm__(".text\n"
        "interrupted_return:\n"
        "endbr64\n"
        "mov $" STRING(SYS_getpid) ", %eax\n"
        "syscall\n"
        "mov %eax, %edi\n"
        "mov $" STRING(SIGUSR2) ", %esi\n"
        "mov $" STRING(SYS_kill) ", %eax\n"
        "syscall\n"
        "mov $" STRING(SYS_rt_sigreturn) ", %eax\n"
        "syscall\n"
        "ud2\n");
// clang-format on
#undef STRING
#undef STRING_

static volatile sig_atomic_t phase;

static void step(int signo) {
    if (signo == SIGUSR1 && !phase)
        phase = 1;
    else if (signo == SIGUSR2 && phase == 1)
        phase = 2;
    else
        _exit(2);
}

static int restorer(void) {
    // x86-64 kernel sigaction layout, with SA_RESTORER.
    const struct {
        void (*handler)(int);
        unsigned long flags;
        void (*restore)(void);
        unsigned long mask;
    } outer = {step, 0x04000000, interrupted_return, 0};

    CHECK(signal(SIGUSR2, step) != SIG_ERR);
    CHECK(!syscall(SYS_rt_sigaction, SIGUSR1, &outer, NULL, sizeof(outer.mask)));
    CHECK(!raise(SIGUSR1) && phase == 2);
    return 0;
}

struct message {
    long type;
    char data[8];
};

int main(int argc, char** argv) {
    char path[256] = {0};
    CHECK(argc == 2 && !strcmp(argv[0], "/app/ipc"));
    CHECK(readlink("/proc/self/exe", path, sizeof(path)) == 8 && !strcmp(path, argv[0]));
    CHECK(access("/mnt/linux/ipc", R_OK) == -1);
    CHECK(restorer() == 0);
    const key_t key = 12345;
    const int flags = IPC_CREAT | IPC_EXCL | 0600;
    if (!strcmp(argv[1], "denied")) {
        CHECK(semget(key, 2, flags) == -1 && errno == EPERM);
        CHECK(shmget(key, 4096, flags) == -1 && errno == EPERM);
        CHECK(msgget(key, flags) == -1 && errno == EPERM);
        return 0;
    }
    const int sem = semget(key, 2, flags);
    const int mem = shmget(key, 8192, flags);
    const int queue = msgget(key, flags);
    CHECK(sem >= 0 && mem >= 0 && queue >= 0);
    // Intentionally leave these names behind once. A fresh domain must
    // still be able to create all three under exactly the same key.
    if (!strcmp(argv[1], "retire"))
        return 0;
    struct semid_ds s = {0};
    CHECK(!semctl(sem, 0, IPC_STAT, &s));
    CHECK(s.sem_perm.__key == key && s.sem_perm.uid == getuid() && s.sem_perm.mode == 0600 &&
          s.sem_nsems == 2);
    struct sembuf steps[] = {{0, 3, SEM_UNDO}, {1, -1, 0}};
    struct timespec limit = {0, 2000000};
    CHECK(semtimedop(sem, steps, 2, &limit) == -1 && errno == EAGAIN);
    CHECK(semctl(sem, 0, GETVAL) == 0 && semctl(sem, 1, GETNCNT) == 0);
    struct shmid_ds m = {0};
    CHECK(!shmctl(mem, IPC_STAT, &m) && m.shm_segsz == 8192 && m.shm_cpid == getpid());
    m.shm_perm.mode = 0640;
    CHECK(!shmctl(mem, IPC_SET, &m));
    char* area = shmat(mem, NULL, 0);
    CHECK(area != (void*)-1);
    strcpy(area, "before");
    const int probe = fork();
    CHECK(probe >= 0);
    if (!probe) {
        struct sigaction action = {.sa_sigaction = fault, .sa_flags = SA_SIGINFO};
        CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGSEGV, &action, NULL));
        mismatched_return();
        _exit(1);
    }
    int code;
    CHECK(waitpid(probe, &code, 0) == probe && WIFEXITED(code) && WEXITSTATUS(code) == 42);
    puts("Linux CET: child received SEGV_CPERR on a mismatched return");
    const int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(semget(key, 2, 0) == sem && shmget(key, 0, 0) == mem && msgget(key, 0) == queue);
        CHECK(!semop(sem, steps, 1));
        CHECK(semctl(sem, 0, GETVAL) == 3);
        CHECK(!strcmp(area, "before"));
        strcpy(area, "after");
        struct message out = {9, "message"};
        CHECK(!msgsnd(queue, &out, sizeof(out.data), IPC_NOWAIT));
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(!strcmp(area, "after") && !semctl(sem, 0, GETVAL));
    CHECK(!shmctl(mem, IPC_STAT, &m) && m.shm_nattch == 1 && m.shm_perm.mode == 0640);
    struct msqid_ds q = {0};
    CHECK(!msgctl(queue, IPC_STAT, &q) && q.msg_qnum == 1 && q.msg_lspid == pid &&
          q.msg_cbytes == 8);
    struct message in = {0};
    CHECK(msgrcv(queue, &in, sizeof(in.data), 9, IPC_NOWAIT) == 8 && in.type == 9 &&
          !strcmp(in.data, "message"));
    CHECK(!shmctl(mem, IPC_RMID, NULL) && !shmdt(area));
    CHECK(!semctl(sem, 0, IPC_RMID) && !msgctl(queue, IPC_RMID, NULL));
    puts("Linux IPC: isolated System V objects and lifecycle passed");
    return 0;
}
