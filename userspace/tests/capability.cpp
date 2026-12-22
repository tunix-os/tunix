// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <dirent.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/resource.h>
#include <poll.h>
#include <time.h>
#include <tunix/capability.h>
#include <tunix/sysctl.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        write(2, "capability: FAILED ", 19);
        write(2, message, strlen(message));
        write(2, "\n", 1);
        _exit(93);
    }
}

void collect(pid_t child, int expected = 0) {
    int status;
    check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              WEXITSTATUS(status) == expected,
          "child completion");
}

uint32_t growth_start;

struct Growth {
    int source;
    int descriptors[160];
};

void* grow(void* pointer) {
    auto& test = *static_cast<Growth*>(pointer);
    while (!__atomic_load_n(&growth_start, __ATOMIC_ACQUIRE))
        futex(&growth_start, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
    for (auto& fd : test.descriptors) {
        fd = fcntl(test.source, F_DUPFD_CLOEXEC, 64);
        check(fd >= 64, "concurrent descriptor growth");
        sched_yield();
    }
    return nullptr;
}

void* restrict_shared(void* pointer) {
    check(!tunix_fd_rights_limit(int(uintptr_t(pointer)), 0), "shared table reduction");
    return nullptr;
}

void check_fd_alias(int high) {
    constexpr char prefix[] = "/dev/fd/";
    char path[sizeof(prefix) + 12];
    snprintf(path, sizeof(path), "%s%d", prefix, high);
    const char* name = path + sizeof(prefix) - 1;
    struct stat info{};
    check(!stat(path, &info) && S_ISCHR(info.st_mode), "stat high FD alias");

    DIR* directory = opendir("/dev/fd");
    check(directory != nullptr, "open FD directory");
    bool found = false;
    while (const auto* entry = readdir(directory))
        if (!strcmp(entry->d_name, name))
            found = entry->d_ino == info.st_ino;
    check(found && !closedir(directory), "enumerate high FD alias with matching inode");

    const int alias = open(path, O_RDONLY);
    char byte = 1;
    check(alias >= 0 && read(alias, &byte, 1) == 1 && !byte && !close(alias), "open high FD alias");
    check(open("/dev/fd/184467440737095516160", O_RDONLY) == -1 && errno == ENOENT,
          "reject overflowing FD alias");
}

void sparse_descriptors() {
    struct rlimit saved;
    check(!getrlimit(RLIMIT_NOFILE, &saved), "read descriptor resource limits");
    constexpr int high = (1 << 20) - 1;
    constexpr int first = 1024, count = 4096;
    const struct rlimit raised{high + 1, high + 1};
    check(!setrlimit(RLIMIT_NOFILE, &raised), "raise descriptor limit above fd_set");

    const int source = open("/dev/zero", O_RDONLY);
    check(source >= 0 && fcntl(source, F_DUPFD, high) == high, "allocate sparse high descriptor");
    tunix_sysctl_request ceiling{};
    ceiling.version = TUNIX_SYSCTL_VERSION;
    ceiling.bytes = sizeof(ceiling);
    ceiling.operation = TU_SYSCTL_READ;
    strcpy(ceiling.name, "fs.nr_open");
    check(!tunix_sysctl(&ceiling) && ceiling.value == high + 1, "read FD ceiling");
    ceiling.operation = TU_SYSCTL_WRITE;
    ceiling.flags = 0;
    ceiling.value = high;
    check(!tunix_sysctl(&ceiling) && setrlimit(RLIMIT_NOFILE, &raised) == -1 && errno == EPERM &&
              fcntl(high, F_GETFD) == 0,
          "lower FD ceiling without revocation");
    ceiling.flags = 0;
    ceiling.value = high + 1;
    check(!tunix_sysctl(&ceiling), "restore FD ceiling");
    check_fd_alias(high);
    timespec before{}, grown{}, closed{};
    clock_gettime(CLOCK_MONOTONIC, &before);
    for (int i = first; i < first + count; ++i)
        check(fcntl(source, F_DUPFD_CLOEXEC, first) == i, "lowest free dense descriptor");
    clock_gettime(CLOCK_MONOTONIC, &grown);
    check(!close(first + 32) && fcntl(source, F_DUPFD_CLOEXEC, first) == first + 32,
          "reuse a hole in a formerly full subtree");

    pollfd watches[1200];
    for (auto& item : watches)
        item = {-1, 0, 0};
    watches[0] = {high, POLLIN, 0};
    watches[1199] = {first + count - 1, POLLIN, 0};
    check(poll(watches, 1200, 0) == 2 && watches[0].revents == POLLIN &&
              watches[1199].revents == POLLIN,
          "poll beyond legacy descriptor count");
    timeval immediate{};
    check(select(TU_FDSET_MAX + 1, nullptr, nullptr, nullptr, &immediate) == -1 && errno == EINVAL,
          "stable select ABI");

    int pipefd[2];
    check(!pipe(pipefd), "sparse readiness pipe");
    const int reader = fcntl(pipefd[0], F_DUPFD_CLOEXEC, 32768);
    const int events = epoll_create1(EPOLL_CLOEXEC);
    epoll_event watch{};
    watch.events = EPOLLIN;
    watch.data.u64 = 2701;
    check(reader == 32768 && events >= 0 && !close(pipefd[0]) &&
              !epoll_ctl(events, EPOLL_CTL_ADD, reader, &watch) && write(pipefd[1], "x", 1) == 1 &&
              epoll_wait(events, &watch, 1, 0) == 1 && watch.data.u64 == 2701 &&
              !close_range(reader, reader, 0) && !epoll_wait(events, &watch, 1, 0) &&
              !close(pipefd[1]) && !close(events),
          "high persistent readiness and retirement");

    const auto forked = fork();
    check(forked >= 0, "fork dense and sparse descriptor snapshot");
    if (!forked) {
        check(fcntl(high, F_GETFD) == 0 && fcntl(first + count - 1, F_GETFD) == FD_CLOEXEC,
              "inherit sparse and dense descriptors");
        check(close_range(high, first, CLOSE_RANGE_CLOEXEC) == -1 && errno == EINVAL &&
                  close_range(first, UINT32_MAX, -1) == -1 && errno == EINVAL &&
                  !fcntl(high, F_GETFD),
              "invalid bulk marking has no effect");
        check(!close_range(first, high - 1, CLOSE_RANGE_CLOEXEC) && !fcntl(high, F_GETFD) &&
                  !close_range(first, UINT32_MAX, CLOSE_RANGE_CLOEXEC) &&
                  fcntl(high, F_GETFD) == FD_CLOEXEC && !fcntl(source, F_GETFD),
              "mark sparse range without closing or changing low alias");
        check(!close_range(first, UINT32_MAX, 0) && fcntl(high, F_GETFD) == -1 && errno == EBADF &&
                  fcntl(source, F_GETFD) >= 0,
              "bulk close across sparse gaps preserves lower descriptors");
        _exit(0);
    }
    collect(forked);
    posix_spawn_file_actions_t actions;
    check(!posix_spawn_file_actions_init(&actions) &&
              !posix_spawn_file_actions_adddup2(&actions, high, 8192),
          "spawn actions accept high descriptors");
    char name[] = "/bin/child", argument[] = "sparse-descriptors";
    char* arguments[]{name, argument, nullptr};
    char* environment[]{nullptr};
    pid_t spawned;
    check(!posix_spawn(&spawned, name, &actions, nullptr, arguments, environment) &&
              !posix_spawn_file_actions_destroy(&actions),
          "spawn with high descriptors");
    collect(spawned);
    check(fcntl(high, F_GETFD) == 0 && !setrlimit(RLIMIT_NOFILE, &saved),
          "fork isolation and restore resource limits");
    check(poll(watches, 1, 0) == 1 && watches[0].revents == POLLIN,
          "lower soft limit preserves an already open high descriptor");
    check(!close_range(first, high - 1, 0) && fcntl(first, F_GETFD) == -1 && errno == EBADF &&
              fcntl(high, F_GETFD) == 0 && !close(high) && !close(source),
          "bounded range does not close its upper neighbor");
    clock_gettime(CLOCK_MONOTONIC, &closed);
    auto ns = [](const timespec& t) { return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec; };
    printf("userspace: sparse descriptors passed (4096 duplicates %llu ns, total %llu ns)\n",
           (unsigned long long)(ns(grown) - ns(before)),
           (unsigned long long)(ns(closed) - ns(before)));
}
}

extern "C" void capability_tests() {
    // Begin before any high-slot operation so concurrent duplicators race
    // actual table growth as well as fork's owning descriptor snapshot.
    {
        const auto source = open("/dev/null", O_RDONLY);
        check(source >= 0, "growth source");
        Growth growth[4]{};
        pthread_t threads[4];
        for (unsigned i = 0; i < 4; ++i) {
            growth[i].source = source;
            check(!pthread_create(&threads[i], nullptr, grow, &growth[i]), "growth worker");
        }
        __atomic_store_n(&growth_start, 1u, __ATOMIC_RELEASE);
        futex(&growth_start, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, 4, nullptr);
        for (unsigned i = 0; i < 4; ++i) {
            const auto child = fork();
            check(child >= 0, "concurrent descriptor snapshot");
            if (!child)
                _exit(0);
            collect(child);
        }
        for (auto thread : threads)
            check(!pthread_join(thread, nullptr), "growth join");
        bool seen[TU_OPEN_MAX]{};
        for (auto& worker_result : growth)
            for (auto descriptor : worker_result.descriptors) {
                check(descriptor >= 64 && descriptor < TU_OPEN_MAX && !seen[descriptor] &&
                          fcntl(descriptor, F_GETFD) == FD_CLOEXEC,
                      "unique descriptors and flags");
                seen[descriptor] = true;
                check(!close(descriptor), "growth cleanup");
            }
        close(source);
    }
    // Highest slot crosses every segment and works with both readiness APIs.
    // An old 256-bit fd_set at a guard boundary must still be accepted when
    // nfds only covers that older layout; the syscall copies ceil(nfds/64).
    {
        const int source = open("/dev/zero", O_RDONLY);
        const int high = fcntl(source, F_DUPFD_CLOEXEC, TU_OPEN_MAX - 1);
        check(high == TU_OPEN_MAX - 1, "highest descriptor");
        check_fd_alias(high);
        pollfd item{high, POLLIN, 0};
        check(poll(&item, 1, 0) == 1 && (item.revents & POLLIN), "high poll");
        fd_set bits;
        FD_ZERO(&bits);
        FD_SET(high, &bits);
        timeval timeout{};
        check(select(high + 1, &bits, nullptr, nullptr, &timeout) == 1 && FD_ISSET(high, &bits),
              "high select");
        auto* region = static_cast<char*>(
            mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        check(region != MAP_FAILED && !mprotect(region + 4096, 4096, PROT_NONE),
              "old select guard");
        auto* old = reinterpret_cast<uint64_t*>(region + 4096 - 32);
        memset(old, 0, 32);
        old[source / 64] |= uint64_t(1) << (source % 64);
        check(tunix_syscall6(TU_SELECT, 256, uintptr_t(old), 0, 0, uintptr_t(&timeout), 0) == 1,
              "old select layout");
        check(!munmap(region, 8192) && !close(high) && !close(source), "high cleanup");
    }
    sparse_descriptors();
    uint64_t rights = 0;
    check(tunix_fd_rights_get(-1, &rights) == -1 && errno == EBADF, "invalid descriptor");
    const auto fd = open("/dev/zero", O_RDONLY);
    check(fd >= 3 && !tunix_fd_rights_get(fd, &rights) && rights == TU_RIGHT_ALL,
          "initial authority");
    check(tunix_fd_rights_get(fd, reinterpret_cast<uint64_t*>(1)) == -1 && errno == EFAULT,
          "query copyout");
    check(tunix_fd_rights_limit(fd, 1ull << 63) == -1 && errno == EINVAL, "unknown rights");
    const auto other = dup(fd);
    check(other >= 0, "duplicate before reduction");
    const uint64_t limited = TU_RIGHT_READ | TU_RIGHT_STAT;
    check(!tunix_fd_rights_limit(fd, limited), "reduce rights");
    char byte = 1;
    struct stat status;
    check(read(fd, &byte, 1) == 1 && !byte && !fstat(fd, &status), "permitted operations");
    check(lseek(fd, 0, SEEK_SET) == -1 && errno == EPERM, "seek restriction");
    check(ioctl(fd, 0, nullptr) == -1 && errno == EPERM, "ioctl restriction");
    check(fcntl(fd, F_SETFL, O_NONBLOCK) == -1 && errno == EPERM, "flag restriction");
    check(tunix_fd_rights_limit(fd, TU_RIGHT_ALL) == -1 && errno == EPERM,
          "cannot recover authority");
    check(!tunix_fd_rights_get(other, &rights) && rights == TU_RIGHT_ALL,
          "existing duplicate independent");
    auto child = fork();
    check(child >= 0, "rights fork");
    if (!child) {
        check(!tunix_fd_rights_get(fd, &rights) && rights == limited, "fork inherits rights");
        check(!tunix_fd_rights_limit(fd, 0), "child reduction");
        _exit(0);
    }
    collect(child);
    check(!tunix_fd_rights_get(fd, &rights) && rights == limited, "fork table independence");
    check(dup2(fd, 200) == 200 && !tunix_fd_rights_get(200, &rights) && rights == limited,
          "high duplicate preserves rights");
    check(fcntl(fd, F_DUPFD_CLOEXEC, 201) == 201, "high close-on-exec duplicate");
    constexpr int last = TU_OPEN_MAX - 1;
    check(fcntl(fd, F_DUPFD_CLOEXEC, last) == last, "last close-on-exec duplicate");
    child = fork();
    check(child >= 0, "rights exec fork");
    if (!child) {
        char name[] = "/bin/child", argument[] = "rights";
        char* arguments[] = {name, argument, nullptr};
        execve(name, arguments, nullptr);
        _exit(92);
    }
    collect(child, 43);
    check(!close(200) && !close(201) && !close(last), "high descriptor cleanup");
    pthread_t worker;
    check(!pthread_create(&worker, nullptr, restrict_shared,
                          reinterpret_cast<void*>(uintptr_t(fd))) &&
              !pthread_join(worker, nullptr),
          "shared table worker");
    check(read(fd, &byte, 1) == -1 && errno == EPERM, "shared table rights visible");
    check(!tunix_fd_rights_get(fd, &rights) && !rights, "zero authority");
    const auto restricted = dup(fd);
    check(restricted >= 0 && read(restricted, &byte, 1) == -1 && errno == EPERM,
          "duplicate cannot regain rights");
    close(restricted);
    close(fd);
    close(other);

    const auto directory = open("/dev", O_RDONLY | O_DIRECTORY);
    check(directory >= 0 && !tunix_fd_rights_limit(directory, TU_RIGHT_STAT), "directory rights");
    check(openat(directory, "zero", O_RDONLY) == -1 && errno == EPERM, "lookup restriction");
    check(fchdir(directory) == -1 && errno == EPERM, "cwd restriction");
    tunix_dirent entry;
    check(tunix_syscall6(TU_GETDENTS, directory, uintptr_t(&entry), sizeof(entry), 0, 0, 0) ==
              -EPERM,
          "directory iteration restriction");
    close(directory);
    const auto write_only = open("/dev/null", O_WRONLY);
    check(write_only >= 0 && read(write_only, &byte, 1) == -1 && errno == EBADF,
          "open access mode remains enforced");
    check(!tunix_fd_rights_limit(write_only, TU_RIGHT_READ) && write(write_only, &byte, 1) == -1 &&
              errno == EPERM,
          "write restriction");
    close(write_only);

    const char message[] = "userspace: descriptor authority/growth passed\n";
    write(1, message, sizeof(message) - 1);
}
#endif
