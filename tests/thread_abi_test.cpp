// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/libc/thread_internal.hpp"
#include <kernel/user_deadline.hpp>
#include <tunix/futex_hash.hpp>
#include <semaphore.h>
#include <tunix/sync.h>
#include <tunix/capability.h>

static_assert(sizeof(tunix_thread_stats) == 48 && sizeof(tunix_runtime_stats) == 32);
static_assert(sizeof(pthread_t) == 8 && sizeof(pthread_key_t) == 8);
static_assert(sizeof(pthread_mutex_t) == 32 && alignof(pthread_mutex_t) == 8);
static_assert(sizeof(pthread_cond_t) == 64 && sizeof(pthread_rwlock_t) == 64);
static_assert(sizeof(pthread_attr_t) == 64 && sizeof(pthread_once_t) == 4);
static_assert(offsetof(tunix::thread::Control, prefix) == 0);
static_assert(offsetof(tunix_tcb_prefix, error) == 8);

static_assert(sizeof(sem_t) == 16 && alignof(sem_t) == 8);

int main() {
    const unsigned strides[] = {4, 32, 64, 256, 4096, 65536};
    for (auto stride : strides) {
        unsigned counts[64]{};
        for (unsigned i = 0; i < 256; ++i)
            ++counts[tunix::detail::futex_bucket(0xffff800000012340ull, 0x100000 + i * stride)];
        unsigned occupied = 0;
        for (auto count : counts) {
            occupied += count != 0;
            if (count > 16)
                return 30;
        }
        if (occupied < 48)
            return 31;
    }

    using kernel::user::wait_deadline;
    uint64_t deadline = 0;
    if (!wait_deadline({1, 5}, 10, false, deadline) || deadline != 1000000015)
        return 1;
    if (!wait_deadline({1, 5}, UINT64_MAX, true, deadline) || deadline != 1000000005)
        return 2;
    if (wait_deadline({-1, 0}, 0, false, deadline) || wait_deadline({0, -1}, 0, false, deadline) ||
        wait_deadline({0, 1000000000}, 0, false, deadline) ||
        wait_deadline({INT64_MAX, 0}, 0, true, deadline))
        return 3;
    if (!wait_deadline({0, 0}, UINT64_MAX - 1, false, deadline) || deadline != UINT64_MAX - 1 ||
        wait_deadline({0, 1}, UINT64_MAX - 1, false, deadline) ||
        wait_deadline({0, 0}, UINT64_MAX, false, deadline))
        return 4;
    if (!wait_deadline({0, 0}, 100, true, deadline) || deadline != 0)
        return 5;
    tunix::tls::Layout layout{};
    layout.header = {tunix::tls::version, sizeof(layout), 2, 0, 256, 0, 0};
    layout.modules[0] = {0x10000, 8, 17, 32, 32, 1, 0};
    layout.modules[1] = {0x20000, 16, 65, 64, 128, 3, 0};
    if (!tunix::tls::valid(layout.header))
        return 10;
    for (unsigned mutation = 0; mutation < 9; ++mutation) {
        auto invalid = layout;
        switch (mutation) {
        case 0:
            invalid.header.version++;
            break;
        case 1:
            invalid.header.count = 17;
            break;
        case 2:
            invalid.modules[1].id = 1;
            break;
        case 3:
            invalid.modules[1].offset = 64;
            break;
        case 4:
            invalid.modules[1].alignment = 3;
            break;
        case 5:
            invalid.modules[1].initialized = SIZE_MAX;
            break;
        case 6:
            invalid.modules[1].initializer = UINTPTR_MAX - 3;
            break;
        case 7:
            invalid.modules[1].zero = SIZE_MAX;
            break;
        case 8:
            invalid.header.extent = 64;
            break;
        }
        if (tunix::tls::valid(invalid.header))
            return 11;
    }

    struct {
        tunix::tls::LayoutHeader header;
        tunix::tls::Module records[40];
    } large{};

    large.header = {tunix::tls::sized_version, sizeof(large), 40, 0, 40 * 64, 0, 0};
    for (unsigned i = 0; i < 40; ++i)
        large.records[i] = {0, 0, 1, 64, (i + 1) * 64, i * 2 + 1, 0};
    if (!tunix::tls::valid(large.header) ||
        tunix::tls::find(large.header, 79) != &large.records[39] ||
        tunix::tls::find(large.header, 80) || tunix::tls::find(large.header, 38))
        return 13;
    --large.header.bytes;
    if (tunix::tls::valid(large.header))
        return 14;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
    pthread_rwlock_t rwlock = PTHREAD_RWLOCK_INITIALIZER;
    pthread_once_t once = PTHREAD_ONCE_INIT;
    for (auto word : mutex.__opaque)
        if (word)
            return 6;
    for (auto word : condition.__opaque)
        if (word)
            return 7;
    for (auto word : rwlock.__opaque)
        if (word)
            return 8;
    return once ? 9 : 0;
}
