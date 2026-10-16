#include <sys/mman.h>
#include <tunix/ipc.h>
#include <semaphore.h>
#include <pthread.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* reason) {
    if (!ok) {
        write(2, "named-memory: FAILED ", 21);
        write(2, reason, strlen(reason));
        write(2, "\n", 1);
        _exit(97);
    }
}

void reap(pid_t child) {
    int status;
    check(waitpid(child, &status, 0) == child && !status, "child status");
}

struct Race {
    int fd;
    bool start = false;
};

void* map_race(void* pointer) {
    auto& race = *static_cast<Race*>(pointer);
    while (!__atomic_load_n(&race.start, __ATOMIC_ACQUIRE))
        sched_yield();
    for (unsigned i = 0; i < 256; ++i) {
        auto* mapping = static_cast<unsigned*>(
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, race.fd, 0));
        if (mapping == MAP_FAILED)
            check(errno == EINVAL, "map racing zero length");
        else {
            mapping[0] = i;
            check(mapping[0] == i && !munmap(mapping, 4096), "mapping pins resize exclusion");
        }
    }
    return nullptr;
}

struct CacheRace {
    bool stop = false;
    sem_t* expected;
};

void* cache_race(void* pointer) {
    auto& race = *static_cast<CacheRace*>(pointer);
    while (!__atomic_load_n(&race.stop, __ATOMIC_ACQUIRE)) {
        auto* semaphore = sem_open("/cache-race", 0);
        check(semaphore == race.expected && !sem_close(semaphore), "concurrent named cache");
    }
    return nullptr;
}

}

extern "C" void named_memory_tests() {
    const auto oldmask = umask(0077);
    const int fd = shm_open("/storage", O_CREAT | O_EXCL | O_RDWR, 0666);
    check(fd >= 0 && umask(oldmask) == 0077, "create shared name");

    struct stat status {};

    check(!fstat(fd, &status) && status.st_size == 0 && (status.st_mode & 0777) == 0600,
          "initial size and masked mode");
    check(fcntl(fd, F_GETFD) == FD_CLOEXEC, "shm close-on-exec");
    check(shm_open("/storage", O_CREAT | O_EXCL | O_RDWR, 0600) == -1 && errno == EEXIST,
          "exclusive creation");
    check(!ftruncate(fd, 5000) && !fstat(fd, &status) && status.st_size == 5000,
          "resize before mapping");
    auto* bytes =
        static_cast<unsigned char*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    check(bytes != MAP_FAILED && bytes[0] == 0 && bytes[4999] == 0, "initial zero storage");
    bytes[0] = 42;
    bytes[4500] = 77;
    check(ftruncate(fd, 4096) == -1 && errno == EBUSY, "live mapping blocks resize");
    const pid_t child = fork();
    check(child >= 0, "named shm fork");
    if (!child) {
        const int other = shm_open("/storage", O_RDONLY, 0);
        check(other >= 0 && ftruncate(other, 1) == -1 && errno == EBADF, "read-only resize denied");
        check(tunix_shm_add_seals(other, TU_SHM_SEAL_WRITE) == -1 && errno == EBADF,
              "read-only descriptor cannot seal another writer");
        auto* view =
            static_cast<unsigned char*>(mmap(nullptr, 8192, PROT_READ, MAP_SHARED, other, 0));
        check(view != MAP_FAILED && view[0] == 42 && view[4500] == 77, "independent named mapping");
        check(mprotect(view, 8192, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
              "read-only maximum");
        check(!munmap(view, 8192) && !close(other), "child map cleanup");
        _exit(0);
    }
    reap(child);
    check(!munmap(bytes, 8192) && !ftruncate(fd, 4100) && !ftruncate(fd, 5000),
          "shrink and regrow");
    bytes =
        static_cast<unsigned char*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    check(bytes != MAP_FAILED && bytes[0] == 42 && bytes[4500] == 0, "truncated suffix zeroed");
    check(!shm_unlink("/storage") && shm_open("/storage", O_RDWR, 0) == -1 && errno == ENOENT,
          "unlink name");
    const int replacement = shm_open("/storage", O_CREAT | O_EXCL | O_RDWR, 0600);

    struct stat newer {};

    check(replacement >= 0 && !fstat(replacement, &newer) && newer.st_ino != status.st_ino,
          "new backing generation");
    check(!close(fd) && bytes[0] == 42 && !munmap(bytes, 8192), "mapping outlives file and name");
    check(!close(replacement) && !shm_unlink("/storage"), "replacement cleanup");

    sem_t* semaphore = sem_open("/tokens", O_CREAT | O_EXCL, 0600u, 0u);
    check(semaphore != SEM_FAILED, "named semaphore create");
    sem_t* duplicate = sem_open("/tokens", 0);
    check(duplicate == semaphore, "same-process named pointer identity");
    check(sem_open("/tokens", O_CREAT | O_EXCL, 0600u, 0u) == SEM_FAILED && errno == EEXIST,
          "semaphore exclusive");
    const pid_t sender = fork();
    check(sender >= 0, "named semaphore fork");
    if (!sender) {
        sem_t* inherited = sem_open("/tokens", 0);
        check(inherited == semaphore && !sem_post(inherited), "fork cache and shared token");
        check(!sem_close(inherited) && !sem_close(duplicate) && !sem_close(semaphore),
              "child reference counts");
        _exit(0);
    }
    check(!sem_wait(semaphore), "cross-process named semaphore wake");
    reap(sender);
    check(!sem_unlink("/tokens") && sem_open("/tokens", 0) == SEM_FAILED && errno == ENOENT,
          "semaphore unlink");
    sem_t* fresh = sem_open("/tokens", O_CREAT | O_EXCL, 0600u, 1u);
    check(fresh != SEM_FAILED && fresh != semaphore && !sem_trywait(fresh),
          "semaphore new generation");
    check(sem_trywait(semaphore) == -1 && errno == EAGAIN, "old semaphore independent");
    check(!sem_close(duplicate) && !sem_post(semaphore) && !sem_wait(semaphore) &&
              !sem_close(semaphore),
          "last close owns mapping release");
    check(!sem_close(fresh) && !sem_unlink("/tokens"), "named semaphore cleanup");
    const int racing = shm_open("/resize-race", O_CREAT | O_EXCL | O_RDWR, 0600);
    check(racing >= 0 && !ftruncate(racing, 4096), "resize race setup");
    Race race{racing};
    pthread_t thread;
    check(!pthread_create(&thread, nullptr, map_race, &race), "map race thread");
    __atomic_store_n(&race.start, true, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 256; ++i) {
        int result = ftruncate(racing, 0);
        check(!result || errno == EBUSY, "truncate races mapping admission");
        result = ftruncate(racing, 4096);
        check(!result || errno == EBUSY, "growth races mapping retirement");
    }
    check(!pthread_join(thread, nullptr) && !close(racing) && !shm_unlink("/resize-race"),
          "resize race cleanup");
    CacheRace cache{false, sem_open("/cache-race", O_CREAT | O_EXCL, 0600u, 0u)};
    check(cache.expected != SEM_FAILED && !pthread_create(&thread, nullptr, cache_race, &cache),
          "fork cache race setup");
    for (unsigned i = 0; i < 8; ++i) {
        const auto child = fork();
        check(child >= 0, "cache race fork");
        if (!child) {
            auto* local = sem_open("/cache-race", 0);
            check(local == cache.expected && !sem_close(local), "child cache lock repaired");
            _exit(0);
        }
        reap(child);
    }
    __atomic_store_n(&cache.stop, true, __ATOMIC_RELEASE);
    check(!pthread_join(thread, nullptr) && !sem_close(cache.expected) &&
              !sem_unlink("/cache-race"),
          "cache race cleanup");
    const char done[] = "userspace: POSIX named memory/semaphores passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
