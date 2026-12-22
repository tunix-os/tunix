// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/mman.h>
#include <stdio.h>
#include <limits.h>
#include <tunix/ipc.h>
#include <semaphore.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <tunix/checked_copy.h>
#include <tunix/event.h>
#if TUNIX_SELF_TESTS || TUNIX_SHARED_RESIZE_TEST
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

void named_object_growth() {
    constexpr unsigned owners = 5, per_owner = 20, count = owners * per_owner;
    for (unsigned owner = 0; owner < owners; ++owner) {
        const auto child = fork();
        check(child >= 0, "named registry owner fork");
        if (!child) {
            check(!setuid(21000 + owner), "named registry owner identity");
            for (unsigned i = 0; i < per_owner; ++i) {
                const auto ordinal = owner * per_owner + i;
                char name[32];
                snprintf(name, sizeof(name), "/many-named-%u", ordinal);
                auto* sem = sem_open(name, O_CREAT | O_EXCL, 0600u, ordinal + 1);
                check(sem != SEM_FAILED && !sem_close(sem), "publish named semaphore");
            }
            _exit(0); // Names retain the objects beyond creator exit.
        }
        reap(child);
    }

    sem_t* live[count]{};
    for (unsigned i = 0; i < count; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "/many-named-%u", i);
        live[i] = sem_open(name, 0);
        int value;
        check(live[i] != SEM_FAILED && !sem_getvalue(live[i], &value) && value == int(i + 1),
              "open beyond former semaphore cache limit");
        auto* duplicate = sem_open(name, 0);
        check(duplicate == live[i] && !sem_close(duplicate), "retain cached semaphore identity");
    }
    for (unsigned i = count; i; --i) {
        char name[32];
        snprintf(name, sizeof(name), "/many-named-%u", i - 1);
        check(!sem_unlink(name) && !sem_close(live[i - 1]), "retire indexed name and mapping");
    }
}

void named_component_lengths() {
    char name[NAME_MAX + 3];
    memset(name, 'x', sizeof(name));
    name[0] = '/';
    name[NAME_MAX + 1] = 0;
    const int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    check(fd >= 0 && !shm_unlink(name) && !close(fd), "NAME_MAX shared-memory component");
    name[NAME_MAX + 1] = 'x';
    name[NAME_MAX + 2] = 0;
    check(shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600) == -1 && errno == ENAMETOOLONG,
          "overlong shared-memory component");
    constexpr auto semaphore_max = NAME_MAX - 4;
    name[semaphore_max + 1] = 0;
    auto* sem = sem_open(name, O_CREAT | O_EXCL, 0600u, 0u);
    check(sem != SEM_FAILED && !sem_unlink(name) && !sem_close(sem),
          "NAME_MAX minus prefix semaphore component");
    name[semaphore_max + 1] = 'x';
    name[semaphore_max + 2] = 0;
    check(sem_open(name, O_CREAT | O_EXCL, 0600u, 0u) == SEM_FAILED && errno == ENAMETOOLONG,
          "overlong semaphore component");

    auto* pages = static_cast<char*>(
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(pages != MAP_FAILED && !mprotect(pages + 4096, 4096, PROT_NONE), "name boundary guard");
    constexpr char edge[] = "/edge-name";
    auto* boundary_name = pages + 4096 - sizeof(edge);
    memcpy(boundary_name, edge, sizeof(edge));
    const int edge_fd = shm_open(boundary_name, O_RDWR | O_CREAT | O_EXCL, 0600);
    check(edge_fd >= 0 && !shm_unlink(boundary_name) && !close(edge_fd) && !munmap(pages, 8192),
          "valid name terminator at page boundary");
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
        check(mapping != MAP_FAILED, "map reserves beyond current EOF");
        unsigned value = i, observed = 0;
        // Shrink may revoke the page between copies; recovered failures are
        // expected. A successful copy must never access reclaimed physical RAM.
        (void)tunix_copy_checked(mapping, &value, sizeof(value));
        (void)tunix_copy_checked(&observed, mapping, sizeof(observed));
        check(!mprotect(mapping, 4096, PROT_NONE) &&
                  !mprotect(mapping, 4096, PROT_READ | PROT_WRITE) && !munmap(mapping, 4096),
              "resize races protect and unmap");
    }
    return nullptr;
}

uintptr_t bus_address;

void backing_fault(int signo, siginfo_t* info, void*) {
    _exit(signo == SIGBUS && info->si_code == BUS_ADRERR && uintptr_t(info->si_addr) == bus_address
              ? 0
              : 99);
}

struct TruncateWait {
    uint64_t* word;
    int mode;
    unsigned ready = 0;
    long result = 0;
    pid_t tid = 0;
};

void* truncate_wait(void* pointer) {
    auto& w = *static_cast<TruncateWait*>(pointer);
    w.tid = gettid();
    __atomic_store_n(&w.ready, 1u, __ATOMIC_RELEASE);
    if (w.mode == 3) {
        tunix_event_wait request{};
        request.version = 1;
        request.bytes = sizeof(request);
        request.event_address = uintptr_t(w.word);
        request.deadline_ns = UINT64_MAX;
        w.result = tunix_wait_events(&request) < 0 ? -errno : 0;
    } else {
        const int operation = w.mode == 0   ? TU_FUTEX_WAIT
                              : w.mode == 2 ? TU_FUTEX_WAIT | TU_FUTEX_PRIVATE
                                            : TU_FUTEX_WAIT64;
        timespec timeout{0, 1000000};
        w.result = tunix_syscall6(TU_FUTEX, long(w.word), operation, 0,
                                  w.mode == 4 ? uintptr_t(&timeout) : 0, 0, 0);
    }
    return nullptr;
}

void interrupt_wait(int) {}

struct ResizeRace {
    int fd;
    unsigned started = 0;
};

void* resize_race(void* pointer) {
    auto& race = *static_cast<ResizeRace*>(pointer);
    __atomic_store_n(&race.started, 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 128; ++i)
        check(!ftruncate(race.fd, 4096) && !ftruncate(race.fd, 8192),
              "concurrent resize transaction");
    return nullptr;
}

void live_resize_tests() {
    const int fd = shm_open("/live-resize", O_CREAT | O_EXCL | O_RDWR, 0600);
    check(fd >= 0, "live create");
    auto* mapping = static_cast<unsigned char*>(
        mmap(nullptr, 12288, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    check(mapping != MAP_FAILED, "reserve zero-length object");
    unsigned char value = 1;
    check(tunix_copy_checked(&value, mapping, 1) == 1, "zero extent checked EOF");
    check(!ftruncate(fd, 8192), "grow existing reservation");
    mapping[0] = 42;
    mapping[4096] = 77;
    mapping[8191] = 99;
    auto* alias = static_cast<unsigned char*>(
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4096));
    check(alias != MAP_FAILED && alias[0] == 77, "offset alias");
    check(!mprotect(alias, 4096, PROT_NONE) && !ftruncate(fd, 4096) &&
              !mprotect(alias, 4096, PROT_READ | PROT_WRITE),
          "inactive leaves invalidated");
    check(mapping[0] == 42 && tunix_copy_checked(&value, alias, 1) == 1,
          "retained prefix and alias EOF");
    const auto child = fork();
    check(child >= 0, "EOF signal child");
    if (!child) {
        struct sigaction action{};
        action.sa_sigaction = backing_fault;
        action.sa_flags = SA_SIGINFO;
        bus_address = uintptr_t(mapping + 4096);
        check(!sigaction(SIGBUS, &action, nullptr), "install SIGBUS handler");
        value = *static_cast<volatile unsigned char*>(mapping + 4096);
        _exit(98);
    }
    reap(child);
    int pipefd[2];
    check(!pipe(pipefd) && write(pipefd[1], mapping + 4096, 1) == -1 && errno == EFAULT,
          "kernel copy reports EFAULT");
    check(!close(pipefd[0]) && !close(pipefd[1]), "copy pipe cleanup");
    check(!ftruncate(fd, 5000) && alias[0] == 0 && mapping[4999] == 0,
          "regrowth uses zero backing");
    mapping[4500] = 33;
    check(!ftruncate(fd, 4100) && !ftruncate(fd, 5000) && mapping[4500] == 0,
          "partial-page regrowth clears suffix");
    // Beyond-EOF writes in the retained page must not leak into a later extent.
    mapping[6000] = 55;
    check(!ftruncate(fd, 7000) && mapping[6000] == 0, "growth clears old page slack");
    for (int mode = 0; mode < 4; ++mode) {
        check(!ftruncate(fd, 8192), "wait extent");
        auto* word = reinterpret_cast<uint64_t*>(mapping + 4096);
        *word = 0;
        TruncateWait wait{word, mode};
        pthread_t thread;
        check(!pthread_create(&thread, nullptr, truncate_wait, &wait), "truncate waiter");
        while (!__atomic_load_n(&wait.ready, __ATOMIC_ACQUIRE))
            sched_yield();
        timespec interval{0, 10000000};
        nanosleep(&interval, nullptr);
        check(!ftruncate(fd, mode == 1 || mode == 3 ? 4100 : 4096), "truncate waited word");
        check(!pthread_join(thread, nullptr) && wait.result == -TU_EFAULT,
              "indefinite truncated wait reports EFAULT");
        check(!ftruncate(fd, 8192) && *word == 0, "wait offset regrowth");
    }
    struct sigaction interrupt{}, old_interrupt{};
    interrupt.sa_handler = interrupt_wait;
    check(!sigaction(SIGUSR1, &interrupt, &old_interrupt), "wait race signal action");
    for (unsigned iteration = 0; iteration < 24; ++iteration) {
        check(!ftruncate(fd, 8192), "wait race extent");
        auto* word = reinterpret_cast<uint64_t*>(mapping + 4096);
        *word = 0;
        TruncateWait wait{word, iteration & 1 ? 1 : 4};
        pthread_t thread;
        check(!pthread_create(&thread, nullptr, truncate_wait, &wait), "wait race thread");
        while (!__atomic_load_n(&wait.ready, __ATOMIC_ACQUIRE))
            sched_yield();
        if (iteration % 3) {
            const auto sent = tgkill(getpid(), wait.tid, SIGUSR1);
            check(!sent || errno == ESRCH, "signal race retired TID");
        } else {
            check(tunix_syscall6(TU_FUTEX, long(word), TU_FUTEX_WAKE, 1, 0, 0, 0) >= 0,
                  "wake races truncation");
        }
        check(!ftruncate(fd, 4096) && !pthread_join(thread, nullptr), "wait race join");
        check(wait.result == 0 || wait.result == -TU_EFAULT || wait.result == -TU_EINTR ||
                  (wait.mode == 4 && wait.result == -TU_ETIMEDOUT),
              "wait race outcome");
    }
    check(!sigaction(SIGUSR1, &old_interrupt, nullptr), "restore signal action");
    // A retained word keeps its identity across a shrink and can still be
    // woken normally. Its frame must not be replaced by boundary processing.
    auto* retained = reinterpret_cast<uint64_t*>(mapping);
    *retained = 0;
    TruncateWait retained_wait{retained, 1};
    pthread_t retained_thread;
    check(!pthread_create(&retained_thread, nullptr, truncate_wait, &retained_wait),
          "retained waiter");
    while (!__atomic_load_n(&retained_wait.ready, __ATOMIC_ACQUIRE))
        sched_yield();
    timespec settle{0, 10000000};
    nanosleep(&settle, nullptr);
    check(!ftruncate(fd, 4100), "retain prefix word");
    __atomic_store_n(retained, uint64_t(1), __ATOMIC_RELEASE);
    check(tunix_syscall6(TU_FUTEX, long(retained), TU_FUTEX_WAKE, 1, 0, 0, 0) >= 0 &&
              !pthread_join(retained_thread, nullptr) &&
              (retained_wait.result == 0 || retained_wait.result == -TU_EAGAIN),
          "retained waiter preserves wake identity");
    check(!ftruncate(fd, 8192), "restore fork race extent");
    ResizeRace race{fd};
    pthread_t resizing;
    check(!pthread_create(&resizing, nullptr, resize_race, &race), "fork resize worker");
    while (!__atomic_load_n(&race.started, __ATOMIC_ACQUIRE))
        sched_yield();
    for (unsigned i = 0; i < 16; ++i) {
        const auto peer = fork();
        check(peer >= 0, "fork during resize");
        if (!peer) {
            for (unsigned pass = 0; pass < 128; ++pass) {
                unsigned char observed;
                (void)tunix_copy_checked(&observed, mapping + 4096, 1);
                check(!mprotect(alias, 4096, PROT_NONE) &&
                          !mprotect(alias, 4096, PROT_READ | PROT_WRITE),
                      "child protect race");
            }
            check(!munmap(mapping, 12288), "child unmap race");
            _exit(0);
        }
        reap(peer);
    }
    check(!pthread_join(resizing, nullptr), "fork resize worker join");
#if TUNIX_SHARED_RESIZE_TEST == 1
    // Split the aliases over two spaces. Each space is below 65,536 regions,
    // while the shared object's aggregate crosses the old reverse-map ceiling.
    const auto many = fork();
    check(many >= 0, "fork alias growth fixture");
    if (!many) {
        unsigned char* last = nullptr;
        for (unsigned i = 0; i < 32769; ++i) {
            last = static_cast<unsigned char*>(mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0));
            check(last != MAP_FAILED, "grow shared aliases");
        }
        check(!tunix_copy_checked(&value, last, 1), "fault final shared alias");
        const auto peer = fork();
        check(peer >= 0, "inherit more than 65536 aggregate aliases");
        if (!peer) {
            check(!ftruncate(fd, 0) && tunix_copy_checked(&value, last, 1) == 1,
                  "truncate child aliases");
            _exit(0);
        }
        reap(peer);
        check(tunix_copy_checked(&value, last, 1) == 1, "truncate invalidated parent aliases");
        _exit(0);
    }
    reap(many);
    check(!ftruncate(fd, 8192), "restore extent after many aliases");
#endif
    const int truncated = shm_open("/live-resize", O_RDWR | O_TRUNC, 0);
    check(truncated >= 0 && tunix_copy_checked(&value, mapping, 1) == 1,
          "O_TRUNC invalidates live mappings");
    check(!close(truncated) && !munmap(mapping, 12288) && !munmap(alias, 8192) && !close(fd) &&
              !shm_unlink("/live-resize"),
          "live cleanup");
    const char done[] = "userspace: live shared resize EOF/aliases/futex/events passed\n";
    write(1, done, sizeof(done) - 1);
}

uint64_t now_ns() {
    timespec now;
    check(!clock_gettime(CLOCK_MONOTONIC, &now), "benchmark clock");
    return uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
}

[[maybe_unused]] void resize_benchmark() {
    puts("shared-resize-bench: ready");
    timespec settle{1, 0};
    nanosleep(&settle, nullptr);
    const int fd = shm_open("/resize-bench", O_CREAT | O_EXCL | O_RDWR, 0600);
    check(fd >= 0 && !ftruncate(fd, 4096), "benchmark object");
    auto* memory =
        static_cast<unsigned char*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    const int zero = open("/dev/zero", O_RDONLY);
    check(memory != MAP_FAILED && zero >= 0, "benchmark mapping");
    for (unsigned i = 0; i < 64; ++i)
        check(read(zero, memory, 4096) == 4096, "warm copy");
    for (unsigned sample = 0; sample < 5; ++sample) {
        const auto start = now_ns();
        for (unsigned i = 0; i < 1024; ++i)
            check(read(zero, memory, 4096) == 4096, "resident kernel copy");
        const auto elapsed = now_ns() - start;
        printf("shared-resize-bench: sample=%u kind=resident-copy iterations=1024 ns=%llu\n",
               sample, (unsigned long long)elapsed);
        const auto fault_start = now_ns();
        for (unsigned i = 0; i < 256; ++i) {
            auto* view = static_cast<volatile unsigned char*>(
                mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0));
            check(view != MAP_FAILED && !*view && !munmap(const_cast<unsigned char*>(view), 4096),
                  "mapping and first fault");
        }
        printf("shared-resize-bench: sample=%u kind=map-fault-unmap iterations=256 ns=%llu\n",
               sample, (unsigned long long)(now_ns() - fault_start));
    }
    check(!close(zero) && !munmap(memory, 4096), "benchmark copy cleanup");
#if TUNIX_SHARED_RESIZE_TEST == 3
    const unsigned page_counts[] = {1, 16, 256}, peer_counts[] = {0, 1, 3};
    for (unsigned pages : page_counts) {
        for (unsigned peers : peer_counts) {
            const size_t bytes = pages * 4096;
            check(!ftruncate(fd, bytes), "benchmark extent");
            memory = static_cast<unsigned char*>(
                mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
            check(memory != MAP_FAILED, "benchmark extent mapping");
            int commands[3][2], replies[3][2];
            pid_t children[3];
            for (unsigned peer = 0; peer < peers; ++peer) {
                check(!pipe(commands[peer]) && !pipe(replies[peer]), "benchmark pipes");
                children[peer] = fork();
                check(children[peer] >= 0, "benchmark fork");
                if (!children[peer]) {
                    unsigned char command;
                    while (read(commands[peer][0], &command, 1) == 1 && command) {
                        for (unsigned page = 0; page < pages; ++page)
                            (void)*static_cast<volatile unsigned char*>(memory + page * 4096);
                        check(write(replies[peer][1], "r", 1) == 1, "benchmark peer ready");
                    }
                    _exit(0);
                }
            }
            uint64_t elapsed = 0;
            for (unsigned iteration = 0; iteration < 32; ++iteration) {
                for (unsigned page = 0; page < pages; ++page)
                    memory[page * 4096] = 1;
                for (unsigned peer = 0; peer < peers; ++peer)
                    check(write(commands[peer][1], "r", 1) == 1, "benchmark refill");
                for (unsigned peer = 0; peer < peers; ++peer) {
                    char response;
                    check(read(replies[peer][0], &response, 1) == 1, "benchmark refill ack");
                }
                const auto start = now_ns();
                check(!ftruncate(fd, 0) && !ftruncate(fd, bytes), "benchmark shrink and grow");
                elapsed += now_ns() - start;
            }
            printf("shared-resize-bench: kind=resize pages=%u spaces=%u iterations=32 ns=%llu\n",
                   pages, peers + 1, (unsigned long long)elapsed);
            for (unsigned peer = 0; peer < peers; ++peer) {
                const char stop = 0;
                check(write(commands[peer][1], &stop, 1) == 1, "benchmark stop");
                reap(children[peer]);
                close(commands[peer][0]);
                close(commands[peer][1]);
                close(replies[peer][0]);
                close(replies[peer][1]);
            }
            check(!munmap(memory, bytes), "benchmark unmap");
        }
    }
#endif
    check(!close(fd) && !shm_unlink("/resize-bench"), "benchmark cleanup");
    puts("shared-resize-bench: passed");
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
#if TUNIX_SHARED_RESIZE_TEST >= 2
    resize_benchmark();
    return;
#endif
    live_resize_tests();
    const auto oldmask = umask(0077);
    const int fd = shm_open("/storage", O_CREAT | O_EXCL | O_RDWR, 0666);
    check(fd >= 0 && umask(oldmask) == 0077, "create shared name");

    struct stat status{};

    check(!fstat(fd, &status) && status.st_size == 0 && (status.st_mode & 0777) == 0600,
          "initial size and masked mode");
    check(fcntl(fd, F_GETFD) == FD_CLOEXEC, "shm close-on-exec");
    check(shm_open("/storage", O_CREAT | O_EXCL | O_RDWR, 0600) == -1 && errno == EEXIST,
          "exclusive creation");
    check(!ftruncate(fd, 5000) && !fstat(fd, &status) && status.st_size == 5000,
          "resize before mapping");
    rlimit original;
    check(!getrlimit(RLIMIT_FSIZE, &original), "read file size ceiling");
    const rlimit limited{4096, original.rlim_max};
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGXFSZ);
    check(!pthread_sigmask(SIG_BLOCK, &blocked, &previous) && !setrlimit(RLIMIT_FSIZE, &limited),
          "limit shared-file growth");
    check(ftruncate(fd, 5001) == -1 && errno == EFBIG && !fstat(fd, &status) &&
              status.st_size == 5000,
          "failed growth preserves extent");
    const timespec instant{};
    check(sigtimedwait(&blocked, nullptr, &instant) == SIGXFSZ && !ftruncate(fd, 4999),
          "size-limit signal and shrink above ceiling");
    check(!setrlimit(RLIMIT_FSIZE, &original) &&
              !pthread_sigmask(SIG_SETMASK, &previous, nullptr) && !ftruncate(fd, 5000),
          "restore shared-file extent and ceiling");
    auto* bytes =
        static_cast<unsigned char*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    check(bytes != MAP_FAILED && bytes[0] == 0 && bytes[4999] == 0, "initial zero storage");
    bytes[0] = 42;
    bytes[4500] = 77;
    check(!ftruncate(fd, 5000), "live mapping allows unchanged size");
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
    check(!ftruncate(fd, 4100) && !ftruncate(fd, 5000) && !munmap(bytes, 8192),
          "shrink and regrow");
    bytes =
        static_cast<unsigned char*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    check(bytes != MAP_FAILED && bytes[0] == 42 && bytes[4500] == 0, "truncated suffix zeroed");
    check(!shm_unlink("/storage") && shm_open("/storage", O_RDWR, 0) == -1 && errno == ENOENT,
          "unlink name");
    const int replacement = shm_open("/storage", O_CREAT | O_EXCL | O_RDWR, 0600);

    struct stat newer{};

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
        check(!result, "truncate races mapping admission");
        result = ftruncate(racing, 4096);
        check(!result, "growth races mapping retirement");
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
    constexpr off_t extent = 1ull << 40;
    constexpr size_t page = 4096;
    const int sparse = shm_open("/sparse-extent", O_CREAT | O_EXCL | O_RDWR, 0600);
    check(sparse >= 0 && !shm_unlink("/sparse-extent") && !ftruncate(sparse, extent),
          "admit a 1-TiB sparse POSIX extent");
    auto* low = static_cast<unsigned char*>(
        mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_SHARED, sparse, 0));
    auto* high = static_cast<unsigned char*>(
        mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_SHARED, sparse, extent - page));
    check(low != MAP_FAILED && high != MAP_FAILED && !*low && !*high,
          "fault distant sparse offsets");
    *low = 7;
    *high = 13;
    check(!ftruncate(sparse, page) && !ftruncate(sparse, extent) && *low == 7 && !*high,
          "sparse truncate retires high slot and preserves low slot");
    check(!munmap(low, page) && !munmap(high, page) && !close(sparse), "sparse object cleanup");
    named_component_lengths();
    named_object_growth();
    const char done[] = "userspace: POSIX named memory/semaphores passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
