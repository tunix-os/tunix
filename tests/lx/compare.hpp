// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

// Compile this workload into both native disk-static and the Linux test ELF.
// The latter is byte-identical in the two guests. Measure steady state here.
// Launch, loader and grant acquisition have a separate end-to-end test.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace lx_comparison {
inline void require(bool condition) {
    if (!condition)
        _exit(106);
}

inline uint64_t now() {
    timespec ts;
    require(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

template <class Operation> uint64_t median(unsigned count, Operation op) {
    // Return picoseconds per operation. Retain sub-nanosecond differences
    // without using floating point in the freestanding native test.
    constexpr unsigned rounds = 7;
    uint64_t times[rounds];
    for (unsigned i = 0; i <= rounds; ++i) {
        const auto start = now();
        for (unsigned n = 0; n < count; ++n)
            op();
        const auto elapsed = now() - start;
        if (!i)
            continue;
        unsigned slot = i - 1;
        while (slot && times[slot - 1] > elapsed) {
            times[slot] = times[slot - 1];
            --slot;
        }
        times[slot] = elapsed;
    }
    return times[rounds / 2] * 1000 / count;
}

struct Relay {
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t event = PTHREAD_COND_INITIALIZER;
    bool reply = false;
    bool stop = false;

    static void* respond(void* argument) {
        auto& state = *static_cast<Relay*>(argument);
        require(!pthread_mutex_lock(&state.mutex));
        for (;;) {
            while (!state.reply && !state.stop)
                require(!pthread_cond_wait(&state.event, &state.mutex));
            if (state.stop)
                break;
            state.reply = false;
            require(!pthread_cond_signal(&state.event));
        }
        require(!pthread_mutex_unlock(&state.mutex));
        return nullptr;
    }

    uint64_t run() {
        pthread_t thread{};
        require(!pthread_create(&thread, nullptr, respond, this));
        require(!pthread_mutex_lock(&mutex));
        const auto cost = median(512, [&] {
            reply = true;
            require(!pthread_cond_signal(&event));
            while (reply)
                require(!pthread_cond_wait(&event, &mutex));
        });
        stop = true;
        require(!pthread_cond_signal(&event));
        require(!pthread_mutex_unlock(&mutex));
        require(!pthread_join(thread, nullptr));
        require(!pthread_cond_destroy(&event) && !pthread_mutex_destroy(&mutex));
        return cost;
    }
};

// Specify eight 32-bit lanes explicitly. GCC's automatic vectorizer can
// make different choices after LTO in the larger native test executable.
using Vector [[gnu::vector_size(32)]] = uint32_t;

[[gnu::noinline]] inline void compute(const Vector* __restrict__ input,
                                      Vector* __restrict__ output) {
    for (unsigned i = 0; i < 16384 / sizeof(Vector); ++i)
        output[i] = (input[i] * 13u + 83u) ^ (input[i] >> 3);
    asm volatile("" : : "r"(output) : "memory");
}

inline int run(const char* label) {
    // Start a real peer before the uncontended case so libc's single-thread
    // shortcut cannot hide the cost paid by multithreaded applications.
    Relay relay;
    const auto handoff = relay.run();
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    const auto mutex =
        median(50000, [&] { require(!pthread_mutex_lock(&lock) && !pthread_mutex_unlock(&lock)); });
    require(!pthread_mutex_destroy(&lock));

    const auto clock = median(40000, [] { require(now() != 0); });
    const auto pid = getpid();
    const auto identity = median(10000, [&] { require(getpid() == pid); });
    alignas(64) static Vector input[8192], output[8192];
    for (unsigned i = 0; i < sizeof(input) / sizeof(*input); ++i)
        for (unsigned lane = 0; lane < 8; ++lane)
            input[i][lane] = (8 * i + lane) * 3;
    const auto vector = median(8000, [] { compute(input, output); });
    require(output[0][3] == 201);

    const int fd = memfd_create("comparison", 0);
    require(fd >= 0 && write(fd, input, sizeof(input)) == ssize_t(sizeof(input)));
    const auto metadata = median(4000, [&] {
        struct stat info{};
        require(!fstat(fd, &info) && info.st_size == off_t(sizeof(input)));
    });
    const auto buffered = median(
        256, [&] { require(pread(fd, output, sizeof(output), 0) == ssize_t(sizeof(output))); });
    require(!memcmp(input, output, sizeof(output)));
    auto* target =
        mmap(nullptr, sizeof(input), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    require(target != MAP_FAILED);
    const auto resident = median(
        256, [&] { require(pread(fd, target, sizeof(input), 0) == ssize_t(sizeof(input))); });
    require(!memcmp(input, target, sizeof(input)) && !munmap(target, sizeof(input)) && !close(fd));

    int fds[2];
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    const auto pair = median(
        4000, [&] { require(write(fds[0], input, 64) == 64 && read(fds[1], output, 64) == 64); });
    require(!memcmp(input, output, 64) && !close(fds[0]) && !close(fds[1]));
    dprintf(1,
            "LX compare %s: clock=%lu getpid=%lu compute16K=%lu mutex=%lu relay=%lu "
            "fstat=%lu pread256K=%lu anon256K=%lu socket64=%lu ps\n",
            label, clock, identity, vector, mutex, handoff, metadata, buffered, resident, pair);
    return 0;
}
} // namespace lx_comparison
