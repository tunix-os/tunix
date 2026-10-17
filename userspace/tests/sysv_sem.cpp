#include <sys/sem.h>
#include <pthread.h>
#include <tunix/capability.h>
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
    int objects[16];
    for (unsigned i = 0; i < 15; ++i) {
        objects[i] = semget(IPC_PRIVATE, 1, 0600);
        check(objects[i] >= 0, "quota allocation");
    }
    check(semget(IPC_PRIVATE, 1, 0600) == -1 && errno == ENOSPC, "quota ceiling");
    for (unsigned i = 0; i < 15; ++i)
        check(!semctl(objects[i], 0, IPC_RMID), "quota cleanup");
    check(!semctl(replacement, 0, IPC_RMID), "replacement cleanup");
    const char done[] = "userspace: SysV semaphore sets passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
