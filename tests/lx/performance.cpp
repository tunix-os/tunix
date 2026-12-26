// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Compiled against the Linux ABI. Compare the exact same operation in one
// worker, alternating path order to avoid favoring the warmed-up path.
#include "compare.hpp"
#include <algorithm>
#include <asm/prctl.h>
#include <grp.h>
#include <x86gprintrin.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <sched.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {
using Clock = int (*)(int, timespec*);

int raw_time(int id, timespec* out) {
    return syscall(SYS_clock_gettime, id, out);
}

uint64_t value(timespec ts) {
    return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

uint64_t now() {
    timespec ts;
    if (raw_time(CLOCK_MONOTONIC, &ts))
        _exit(11);
    return value(ts);
}

uint64_t measure(Clock call) {
    constexpr unsigned samples = 20000;
    const auto start = now();
    uint64_t last = start;
    for (unsigned i = 0; i < samples; ++i) {
        timespec ts;
        if (call(CLOCK_MONOTONIC, &ts) || value(ts) < last)
            _exit(12);
        last = value(ts);
    }
    const auto end = now();
    if (end < last)
        _exit(13);
    return (end - start) / samples;
}

int clocks() {
    auto base = getauxval(AT_SYSINFO_EHDR);
    void* page = reinterpret_cast<void*>(base);
    if (!base || (base & 4095) || memcmp(page, "\177ELF", 4))
        return 21;
    void* vdso = dlopen("linux-vdso.so.1", RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
    if (!vdso)
        return 22;
    auto get = reinterpret_cast<Clock>(dlvsym(vdso, "__vdso_clock_gettime", "LINUX_2.6"));
    if (uintptr_t(get) - base >= 4096 || !mprotect(page, 4096, PROT_WRITE) || !munmap(page, 4096) ||
        !mprotect(reinterpret_cast<void*>(base + 4096), 4096, PROT_WRITE))
        return 23;
    timespec ts;
    if (get(-123, &ts) != -EINVAL || !clock_gettime(-123, &ts) || errno != EINVAL)
        return 24;
    timeval tv;
    unsigned cpu, node;
    if (get(CLOCK_REALTIME, &ts) || gettimeofday(&tv, nullptr) || time(nullptr) < tv.tv_sec ||
        getcpu(&cpu, &node) || node || sched_getcpu() < 0)
        return 25;
    auto pid = fork();
    if (pid == 0)
        _exit(get(CLOCK_MONOTONIC, &ts) || getauxval(AT_SYSINFO_EHDR) != base);
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status)
        return 26;
    constexpr unsigned rounds = 7;
    uint64_t timings[3][rounds];
    Clock paths[] = {clock_gettime, get, raw_time};
    for (unsigned i = 0; i < rounds; ++i)
        for (unsigned j = 0; j < 3; ++j) {
            const auto k = (j + i) % 3;
            timings[k][i] = measure(paths[k]);
        }
    for (auto& row : timings)
        std::sort(row, row + rounds);
    printf("LX clocks: glibc=%lu vdso=%lu syscall=%lu ns/read\n", timings[0][3], timings[1][3],
           timings[2][3]);
    return 0;
}

using Stats = uint64_t (*)(uint64_t*);

int exchange(const int fds[2], size_t bytes, unsigned iterations, uint64_t& cost) {
    char source[4096]{}, destination[4096];
    if (!bytes || bytes > sizeof(source))
        return 38;
    const auto start = now();
    for (unsigned i = 0; i < iterations; ++i) {
        source[bytes - 1] = char(i);
        // TCP is a byte stream. Neither the first segment nor an offer
        // has to coincide with the application record boundary.
        for (size_t offset = 0; offset < bytes;) {
            const auto n = write(fds[0], source + offset, bytes - offset);
            if (n <= 0)
                return 36;
            offset += size_t(n);
        }
        for (size_t offset = 0; offset < bytes;) {
            const auto n = read(fds[1], destination + offset, bytes - offset);
            if (n <= 0)
                return 37;
            offset += size_t(n);
        }
        if (memcmp(source, destination, bytes))
            return 31;
    }
    cost = (now() - start) / iterations;
    return 0;
}

int streams(bool direct) {
    auto stats = reinterpret_cast<Stats>(dlsym(RTLD_DEFAULT, "__tunix_transport_stats_v1"));
    if (!!stats != direct)
        return 30;
    uint64_t waits = 0;
    auto count = [&] { return stats ? stats(&waits) : 0; };
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds))
        return 32;
    uint64_t cost;
    if (int error = exchange(fds, 1, 8, cost))
        return error;
    for (size_t bytes : {64, 4096}) {
        uint64_t costs[5];
        const auto begin = count();
        for (auto& elapsed : costs)
            if (int error = exchange(fds, bytes, 1000, elapsed))
                return error;
        auto done = count() - begin;
        std::sort(costs, costs + 5);
        dprintf(1, "LX socketpair: bytes=%zu %s=%lu ns/pair direct=%lu waits=%lu\n", bytes,
                direct ? "glibc" : "syscall", costs[2], done, waits);
        if (direct && done != 10000)
            return 33;
    }
    // An attempted copy to an inaccessible destination cannot consume
    // the payload. Read it again with a valid buffer on this descriptor.
    char token;
    auto bad = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bad == MAP_FAILED || send(fds[0], "z", 1, 0) != 1 || recv(fds[1], bad, 1, 0) != -1 ||
        errno != EFAULT || munmap(bad, 4096) || recv(fds[1], &token, 1, MSG_DONTWAIT) != 1 ||
        token != 'z')
        return 34;
    // An inherited cache must not permit the child to impersonate the
    // parent. A shared open description remains usable via mediation.
    auto pid = fork();
    if (!pid)
        _exit(write(fds[0], "f", 1) != 1);
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status ||
        recv(fds[1], &token, 1, MSG_DONTWAIT) != 1 || token != 'f')
        return 35;
    close(fds[0]);
    close(fds[1]);
    return 0;
}

int network(bool direct) {
    auto stats = reinterpret_cast<Stats>(dlsym(RTLD_DEFAULT, "__tunix_transport_stats_v1"));
    uint64_t waits = 0;
    auto count = [&] { return stats ? stats(&waits) : 0; };
    sockaddr_in loopback{};
    loopback.sin_family = AF_INET;
    loopback.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int server = socket(AF_INET, SOCK_STREAM, 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    auto addr = reinterpret_cast<sockaddr*>(&loopback);
    socklen_t len = sizeof(loopback);
    if (bind(server, addr, len) || getsockname(server, addr, &len) || listen(server, 1) ||
        connect(client, addr, len))
        return 40;
    int peer = accept(server, nullptr, nullptr);
    if (peer < 0)
        return 41;
    for (size_t bytes : {64, 4096}) {
        uint64_t costs[5];
        const int fds[] = {client, peer};
        const auto begin = count();
        for (auto& cost : costs)
            if (int error = exchange(fds, bytes, 64, cost))
                return error;
        auto done = count() - begin;
        std::sort(costs, costs + 5);
        dprintf(1, "LX TCP: bytes=%zu %s=%lu ns/pair direct=%lu waits=%lu\n", bytes,
                direct ? "glibc" : "syscall", costs[2], done, waits);
        if (direct && !done)
            return 42;
    }
    close(peer);
    close(client);
    close(server);
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "reference")) {
        if (setgroups(0, nullptr) || setgid(1001) || setuid(1001))
            return 50;
        unsigned long cet = 0;
        if (syscall(SYS_arch_prctl, ARCH_SHSTK_STATUS, &cet) || cet != ARCH_SHSTK_SHSTK ||
            !_get_ssp())
            return 51;
        return lx_comparison::run("linux");
    }
    const bool compare = argc == 2 && !strcmp(argv[1], "compare");
    if (compare)
        lx_comparison::run("worker");
    const bool direct = argc == 1 || compare;
    if (direct)
        if (auto error = clocks())
            return error;
    if (auto error = streams(direct))
        return error;
    return network(direct);
}
