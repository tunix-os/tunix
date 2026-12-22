// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/sem.h>
#include <pthread.h>
#include <tunix/capability.h>
#include <tunix/sysctl.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* text) {
    if (!ok) {
        write(2, "sysv-sem: FAILED ", 17);
        write(2, text, strlen(text));
        write(2, "\n", 1);
        _exit(94);
    }
}

void reap(pid_t child) {
    int status;
    check(waitpid(child, &status, 0) == child && !status, "child status");
}

void wait_count(int set, int command) {
    timespec start, time;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (!semctl(set, 0, command)) {
        sched_yield();
        clock_gettime(CLOCK_MONOTONIC, &time);
        check(time.tv_sec - start.tv_sec < 5, "wait registration deadline");
    }
}

void capacity_checks() {
    constexpr unsigned semaphores = 1024;
    constexpr unsigned operations = 500;
    const int set = semget(IPC_PRIVATE, semaphores, 0600);
    check(set >= 0, "large set creation");
    unsigned short values[semaphores]{};
    values[semaphores - 1] = 11;
    semun argument{};
    argument.array = values;
    check(!semctl(set, 0, SETALL, argument), "large set initialization");
    values[semaphores - 1] = 0;
    check(!semctl(set, 0, GETALL, argument) && values[semaphores - 1] == 11, "large set snapshot");
    sembuf batch[operations + 1]{};
    for (unsigned i = 0; i < operations; ++i)
        batch[i] = {static_cast<unsigned short>(i + 64), 1, 0};
    check(semop(set, batch, operations + 1) == -1 && errno == E2BIG,
          "Linux operation count default");
    batch[operations - 1] = {0, -1, IPC_NOWAIT};
    check(semop(set, batch, operations) == -1 && errno == EAGAIN && semctl(set, 64, GETVAL) == 0 &&
              semctl(set, operations + 62, GETVAL) == 0,
          "rollback after hundreds of operations");
    batch[operations - 1] = {operations + 63, 1, 0};
    check(!semop(set, batch, operations) && semctl(set, operations + 63, GETVAL) == 1,
          "commit full Linux-default operation batch");

    tunix_sysctl_request tuning{};
    tuning.version = TUNIX_SYSCTL_VERSION;
    tuning.bytes = sizeof(tuning);
    tuning.operation = TU_SYSCTL_READ;
    strcpy(tuning.name, "kern.sysv.semopm");
    check(!tunix_sysctl(&tuning) && tuning.value == operations, "inspect operation default");
    tuning.operation = TU_SYSCTL_WRITE;
    tuning.flags = 0;
    tuning.value = operations + 1;
    check(!tunix_sysctl(&tuning), "raise batch limit");
    sembuf zero[operations + 1]{};
    check(!semop(set, zero, operations + 1), "commit larger tuned operation batch");
    tuning.flags = 0;
    tuning.value = operations;
    check(!tunix_sysctl(&tuning), "restore batch limit");

    const auto child = fork();
    check(child >= 0, "large sparse undo fork");
    if (!child) {
        sembuf abort[]{{64, -1, SEM_UNDO}, {0, -1, IPC_NOWAIT}};
        check(semop(set, abort, 2) == -1 && errno == EAGAIN && semctl(set, 64, GETVAL) == 1,
              "rollback tentative undo entry");
        for (unsigned i = 0; i < operations; ++i) {
            batch[i].sem_op = -1;
            batch[i].sem_flg = SEM_UNDO;
        }
        check(!semop(set, batch, operations) && semctl(set, operations + 63, GETVAL) == 0,
              "grow sparse undo entries");
        _exit(0);
    }
    reap(child);
    check(semctl(set, 64, GETVAL) == 1 && semctl(set, operations + 63, GETVAL) == 1 &&
              semctl(set, semaphores - 1, GETVAL) == 11,
          "exit restores changed members and preserves untouched members");
    check(!semctl(set, 0, IPC_RMID), "retire large set");

    const auto ordinary = fork();
    check(ordinary >= 0, "registry credentials fork");
    if (!ordinary) {
        check(!setuid(23000), "ordinary registry user");
        int sets[80]{};
        constexpr int key_base = -0x224500;
        for (unsigned i = 0; i < sizeof(sets) / sizeof(sets[0]); ++i) {
            const int key = key_base + int(i);
            sets[i] = semget(key, 1, IPC_CREAT | IPC_EXCL | 0600);
            check(sets[i] >= 0 && semget(key, 0, 0600) == sets[i], "grow indexed set registry");
        }
        for (int id : sets)
            check(!semctl(id, 0, IPC_RMID), "retire indexed set");
        _exit(0);
    }
    reap(ordinary);
}

}

extern "C" void sysv_semaphore_tests() {
    const int set = semget(0x123456, 2, IPC_CREAT | IPC_EXCL | 0600);
    check(set >= 0, "create");
    check(semget(0x123456, 0, 0600) == set, "lookup");
    check(semget(0x123456, 2, IPC_CREAT | IPC_EXCL) == -1 && errno == EEXIST, "exclusive");
    check(semget(0x123456, 3, 0) == -1 && errno == EINVAL, "existing size");
    unsigned short values[2] = {2, 0};
    semun argument{};
    argument.array = values;
    check(!semctl(set, 0, SETALL, argument), "setall");
    sembuf atomic[] = {{0, -1, 0}, {1, -1, IPC_NOWAIT}};
    check(semop(set, atomic, 2) == -1 && errno == EAGAIN && semctl(set, 0, GETVAL) == 2,
          "atomic rollback");
    atomic[1] = {0, -1, 0};
    check(!semop(set, atomic, 2) && !semctl(set, 0, GETVAL), "ordered duplicate operations");
    sembuf increase{0, 2, 0};
    check(!semop(set, &increase, 1) && semctl(set, 0, GETPID) == getpid(), "operation identity");
    semid_ds state{};
    argument.buf = &state;
    check(!semctl(set, 0, IPC_STAT, argument) && state.sem_nsems == 2 &&
              state.sem_perm.cuid == getuid(),
          "stat");

    struct ConcurrentUndo {
        int set;
        unsigned ready = 0, go = 0;
    } concurrent{set};

    pthread_t workers[8];
    for (auto& worker : workers)
        check(!pthread_create(
                  &worker, nullptr,
                  [](void* pointer) -> void* {
                      auto& context = *static_cast<ConcurrentUndo*>(pointer);
                      __atomic_add_fetch(&context.ready, 1u, __ATOMIC_RELEASE);
                      while (!__atomic_load_n(&context.go, __ATOMIC_ACQUIRE))
                          sched_yield();
                      for (unsigned i = 0; i < 64; ++i) {
                          sembuf operations[] = {{0, 1, SEM_UNDO}, {0, -1, SEM_UNDO}};
                          check(!semop(context.set, operations, 2), "concurrent undo publication");
                      }
                      return nullptr;
                  },
                  &concurrent),
              "undo worker create");
    while (__atomic_load_n(&concurrent.ready, __ATOMIC_ACQUIRE) != 8)
        sched_yield();
    __atomic_store_n(&concurrent.go, 1u, __ATOMIC_RELEASE);
    for (auto worker : workers)
        check(!pthread_join(worker, nullptr), "undo worker join");
    check(semctl(set, 0, GETVAL) == 2, "concurrent undo atomic values");
    pid_t child = fork();
    check(child >= 0, "undo fork");
    if (!child) {
        sembuf take{0, -1, SEM_UNDO};
        check(!semop(set, &take, 1) && semctl(set, 0, GETVAL) == 1, "undo acquire");
        const pid_t grandchild = fork();
        check(grandchild >= 0, "undo inheritance fork");
        if (!grandchild)
            _exit(0);
        reap(grandchild);
        check(semctl(set, 0, GETVAL) == 1, "fork does not inherit undo");
        _exit(0);
    }
    reap(child);
    check(semctl(set, 0, GETVAL) == 2, "exit undo applied before wait status");
    child = fork();
    check(child >= 0, "clear undo fork");
    if (!child) {
        sembuf take{0, -1, SEM_UNDO};
        check(!semop(set, &take, 1), "undo before reset");
        semun reset{};
        reset.val = 2;
        check(!semctl(set, 0, SETVAL, reset), "setval clears undo");
        _exit(0);
    }
    reap(child);
    check(semctl(set, 0, GETVAL) == 2, "cleared undo not reapplied");
    check(semop(set, reinterpret_cast<sembuf*>(1), 1) == -1 && errno == EFAULT &&
              semctl(set, 0, GETVAL) == 2,
          "bad operation pointer preserves state");
    child = fork();
    check(child >= 0, "zero waiter fork");
    if (!child) {
        sembuf zero{0, 0, 0};
        check(!semop(set, &zero, 1), "wait zero");
        _exit(0);
    }
    wait_count(set, GETZCNT);
    argument.val = 0;
    check(!semctl(set, 0, SETVAL, argument), "wake zero waiter");
    reap(child);
    child = fork();
    check(child >= 0, "removal waiter fork");
    if (!child) {
        sembuf prepare[] = {{0, 1, SEM_UNDO}, {0, -1, 0}};
        check(!semop(set, prepare, 2), "removed set owns undo reference");
        sembuf take{0, -1, 0};
        check(semop(set, &take, 1) == -1 && errno == EIDRM, "removal interrupts blocked operation");
        _exit(0);
    }
    wait_count(set, GETNCNT);
    check(!semctl(set, 0, IPC_RMID), "remove");
    reap(child);
    check(semctl(set, 0, GETVAL) == -1 && errno == EINVAL, "stale identifier");
    const int replacement = semget(0x123456, 2, IPC_CREAT | IPC_EXCL | 0600);
    check(replacement >= 0 && replacement != set, "generation identity");
    child = fork();
    check(child >= 0, "permission fork");
    if (!child) {
        check(!setgid(1001) && !setuid(1001), "drop identity");
        check(semget(0x123456, 0, 0400) == -1 && errno == EACCES, "lookup permission");
        check(semctl(replacement, 0, GETVAL) == -1 && errno == EACCES, "read permission");
        check(semctl(replacement, 0, IPC_RMID) == -1 && errno == EPERM, "removal permission");
        _exit(0);
    }
    reap(child);
    child = fork();
    check(child >= 0, "capability fork");
    if (!child) {
        check(!tunix_cap_enter() && semget(0x123456, 0, 0) == -1 && errno == EPERM,
              "ambient namespace denied");
        _exit(0);
    }
    reap(child);
    check(!semctl(replacement, 0, IPC_RMID), "replacement cleanup");
    capacity_checks();
    const char done[] = "userspace: SysV semaphore sets passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
