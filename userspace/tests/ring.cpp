// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/ring.h>
#include <tunix/ipc.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* reason) {
    if (!ok) {
        write(2, "ring: FAILED ", 13);
        write(2, reason, strlen(reason));
        write(2, "\n", 1);
        _exit(93);
    }
}
}

extern "C" void ring_tests() {
    const int object = tunix_shm_create(8192, O_CLOEXEC);
    check(object >= 0, "storage");
    auto* storage =
        static_cast<char*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
    check(storage != MAP_FAILED, "mapping");
    tunix_ring request, reply;
    check(!tunix_ring_bytes(3, 64) && !tunix_ring_bytes(0, 1), "invalid geometry");
    check(!tunix_ring_init(&request, storage, 4096, 8, 64) &&
              !tunix_ring_init(&reply, storage + 4096, 4096, 8, 64),
          "initialize");
    uint64_t value = 7;
    check(tunix_ring_receive(&request, &value, sizeof(value), MSG_DONTWAIT, nullptr) == -1 &&
              errno == EAGAIN,
          "empty");
    for (unsigned i = 0; i < 8; ++i)
        check(tunix_ring_send(&request, &value, sizeof(value), MSG_DONTWAIT, nullptr) == 8, "fill");
    check(tunix_ring_send(&request, &value, sizeof(value), MSG_DONTWAIT, nullptr) == -1 &&
              errno == EAGAIN,
          "backpressure");
    check(tunix_ring_receive(&request, &value, 1, MSG_DONTWAIT, nullptr) == -1 && errno == EMSGSIZE,
          "short receive preserves record");
    for (unsigned i = 0; i < 8; ++i)
        check(tunix_ring_receive(&request, &value, sizeof(value), 0, nullptr) == 8 && value == 7,
              "drain");
    // Corrupt peer metadata without allowing it to control buffer addresses.
    auto* words = reinterpret_cast<uint64_t*>(storage);
    words[0] = 100;
    check(tunix_ring_receive(&request, &value, 8, MSG_DONTWAIT, nullptr) == -1 && errno == EIO,
          "invalid distance");
    check(!tunix_ring_init(&request, storage, 4096, 8, 64), "reset quiescent ring");
    words[0] = words[8] = UINT64_MAX - 3;
    for (unsigned i = 0; i < 16; ++i)
        check(tunix_ring_send(&request, &value, 8, 0, nullptr) == 8 &&
                  tunix_ring_receive(&request, &value, 8, 0, nullptr) == 8,
              "counter wrap");
    check(!tunix_ring_init(&request, storage, 4096, 8, 64), "reset for length test");
    check(tunix_ring_send(&request, &value, 8, 0, nullptr) == 8, "length record");
    *reinterpret_cast<uint32_t*>(storage + 128) = UINT32_MAX;
    check(tunix_ring_receive(&request, &value, 8, MSG_DONTWAIT, nullptr) == -1 && errno == EIO,
          "invalid length");
    check(!tunix_ring_init(&request, storage, 4096, 8, 64), "reset for fork");
    const pid_t child = fork();
    check(child >= 0, "fork");
    if (!child) {
        check(!munmap(storage, 8192), "remove inherited map");
        storage = static_cast<char*>(mmap(reinterpret_cast<void*>(0x6200000000ull), 8192,
                                          PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        check(storage != MAP_FAILED && !tunix_ring_attach(&request, storage, 4096, 8, 64) &&
                  !tunix_ring_attach(&reply, storage + 4096, 4096, 8, 64),
              "remapped attachment");
        for (uint64_t i = 0; i < 1024; ++i) {
            check(tunix_ring_receive(&request, &value, 8, 0, nullptr) == 8 && value == i,
                  "child request");
            ++value;
            check(tunix_ring_send(&reply, &value, 8, 0, nullptr) == 8, "child reply");
        }
        check(!tunix_ring_close(&reply, 1), "producer close");
        check(tunix_ring_receive(&request, &value, 8, 0, nullptr) == 0, "parent EOF");
        _exit(0);
    }
    for (uint64_t i = 0; i < 1024; ++i) {
        value = i;
        check(tunix_ring_send(&request, &value, 8, 0, nullptr) == 8 &&
                  tunix_ring_receive(&reply, &value, 8, 0, nullptr) == 8 && value == i + 1,
              "roundtrip");
    }
    check(!tunix_ring_close(&request, 1) && tunix_ring_receive(&reply, &value, 8, 0, nullptr) == 0,
          "drained peer EOF");
    int status;
    check(waitpid(child, &status, 0) == child && !status, "child exit");
    check(!tunix_ring_init(&request, storage, 4096, 8, 64), "reset timeout test");
    timespec expired{};
    check(tunix_ring_receive(&request, &value, 8, 0, &expired) == -1 && errno == ETIMEDOUT,
          "deadline");
    check(!tunix_ring_close(&request, 0) &&
              tunix_ring_send(&request, &value, 8, 0, nullptr) == -1 && errno == EPIPE,
          "consumer close");
    close(object);
    check(!munmap(storage, 8192), "cleanup");
    const char done[] = "userspace: shared rings passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
