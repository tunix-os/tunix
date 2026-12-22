// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/ring.h>
#include "wait_internal.hpp"

namespace {
struct alignas(64) Cursor {
    uint64_t index;
    uint64_t event;
    uint32_t sleeping;
    uint32_t closed;
};

struct Header {
    Cursor producer, consumer;
};

static_assert(sizeof(Header) == 128);

// Cached tuning only: both REP forms are valid on every admitted CPU.
// Userspace copies avoid the bootstrap libc byte loop for bulk ring records.
void copy_record(void* destination, const void* source, size_t bytes) {
    static unsigned tuning;
    unsigned features = __atomic_load_n(&tuning, __ATOMIC_RELAXED);
    if (!features) {
        unsigned a = 7, b, c = 0, d;
        asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        features = 1 | ((b & (1u << 9)) ? 2u : 0u) | ((d & (1u << 4)) ? 4u : 0u);
        __atomic_store_n(&tuning, features, __ATOMIC_RELAXED);
    }
    if ((features & 4) || ((features & 2) && bytes >= 256)) {
        asm volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(bytes) : : "memory");
    } else {
        size_t words = bytes / 8;
        asm volatile("rep movsq" : "+D"(destination), "+S"(source), "+c"(words) : : "memory");
        bytes %= 8;
        asm volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(bytes) : : "memory");
    }
}

ssize_t failure(int error) {
    errno = error;
    return -1;
}

bool valid(const tunix_ring* ring) {
    return ring && ring->storage && !(uintptr_t(ring->storage) & 63) &&
           tunix_ring_bytes(ring->capacity, ring->payload) &&
           ring->stride == ((ring->payload + 4 + 7) & ~size_t(7));
}

void notify(Cursor& cursor) {
    // The event changes even on closure, when the data index stays unchanged.
    __atomic_add_fetch(&cursor.event, 1, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&cursor.sleeping, 0, __ATOMIC_SEQ_CST))
        tunix::sync::wake(reinterpret_cast<uint32_t*>(&cursor.event), 1, true);
}

ssize_t transfer(tunix_ring* ring, void* buffer, size_t bytes, int flags, const timespec* deadline,
                 bool send) {
    if (!valid(ring) || (flags & ~MSG_DONTWAIT) || (!buffer && bytes))
        return failure(EINVAL);
    if (send && (!bytes || bytes > ring->payload))
        return failure(EMSGSIZE);
    timespec time{};
    if (deadline) {
        const int error = tunix::sync::deadline(CLOCK_MONOTONIC, deadline);
        if (error)
            return failure(error);
        time = *deadline;
        if (time.tv_sec < 0)
            time = {};
        deadline = &time;
    }
    auto& header = *static_cast<Header*>(ring->storage);
    auto& own = send ? header.producer : header.consumer;
    auto& peer = send ? header.consumer : header.producer;
    for (;;) {
        const auto event = __atomic_load_n(&peer.event, __ATOMIC_ACQUIRE);
        const auto head = __atomic_load_n(&header.consumer.index, __ATOMIC_ACQUIRE);
        const auto tail = __atomic_load_n(&header.producer.index, __ATOMIC_ACQUIRE);
        // Unsigned distance remains valid across wrap. Modulo uses trusted
        // capacity, and no pointer is derived from an unchecked peer length.
        const uint64_t used = tail - head;
        if (used > ring->capacity)
            return failure(EIO);
        if (__atomic_load_n(&own.closed, __ATOMIC_ACQUIRE))
            return failure(EPIPE);
        const bool closed = __atomic_load_n(&peer.closed, __ATOMIC_ACQUIRE);
        if (send && closed)
            return failure(EPIPE);
        if ((send && used < ring->capacity) || (!send && used)) {
            const uint64_t index = send ? tail : head;
            auto* slot = static_cast<unsigned char*>(ring->storage) + sizeof(Header) +
                         (index % ring->capacity) * ring->stride;
            size_t length = bytes;
            if (send) {
                copy_record(slot + 4, buffer, length);
                __atomic_store_n(reinterpret_cast<uint32_t*>(slot), uint32_t(length),
                                 __ATOMIC_RELAXED);
            } else {
                length = __atomic_load_n(reinterpret_cast<uint32_t*>(slot), __ATOMIC_RELAXED);
                if (!length || length > ring->payload)
                    return failure(EIO);
                if (length > bytes)
                    return failure(EMSGSIZE);
                copy_record(buffer, slot + 4, length);
            }
            __atomic_store_n(&own.index, index + 1, __ATOMIC_RELEASE);
            notify(own);
            return ssize_t(length);
        }
        if (!send && closed)
            return 0;
        if (flags & MSG_DONTWAIT)
            return failure(EAGAIN);
        tunix::sync::brief_wait(reinterpret_cast<uint32_t*>(&peer.event), uint32_t(event));
        __atomic_store_n(&peer.sleeping, 1, __ATOMIC_SEQ_CST);
        // Paired with the publisher's exchange: either it observes enrollment,
        // or this check observes publication. The futex checks the full event.
        int error = 0;
        if (__atomic_load_n(&peer.event, __ATOMIC_SEQ_CST) == event)
            error = tunix::sync::park64(&peer.event, event, deadline);
        __atomic_store_n(&peer.sleeping, 0, __ATOMIC_SEQ_CST);
        if (error && error != EAGAIN)
            return failure(error);
    }
}
}

extern "C" size_t tunix_ring_bytes(size_t capacity, size_t payload) {
    // Lengths occupy 32 bits in the ring ABI. Capacity is set by the
    // caller's backing budget and the addressable size of the layout.
    if (!capacity || (capacity & (capacity - 1)) || !payload || payload > UINT32_MAX ||
        payload > SIZE_MAX - 11)
        return 0;
    const size_t stride = (payload + 11) & ~size_t(7);
    if (capacity > (SIZE_MAX - sizeof(Header)) / stride)
        return 0;
    return sizeof(Header) + capacity * stride;
}

extern "C" int tunix_ring_attach(tunix_ring* ring, void* storage, size_t bytes, size_t capacity,
                                 size_t payload) {
    const auto needed = tunix_ring_bytes(capacity, payload);
    if (!ring || !storage || (uintptr_t(storage) & 63) || !needed || bytes < needed)
        return int(failure(EINVAL));
    *ring = {storage, capacity, payload, (payload + 11) & ~size_t(7)};
    return 0;
}

extern "C" int tunix_ring_init(tunix_ring* ring, void* storage, size_t bytes, size_t capacity,
                               size_t payload) {
    if (tunix_ring_attach(ring, storage, bytes, capacity, payload))
        return -1;
    memset(storage, 0, sizeof(Header));
    return 0;
}

extern "C" ssize_t tunix_ring_send(tunix_ring* ring, const void* data, size_t bytes, int flags,
                                   const timespec* deadline) {
    return transfer(ring, const_cast<void*>(data), bytes, flags, deadline, true);
}

extern "C" ssize_t tunix_ring_receive(tunix_ring* ring, void* data, size_t bytes, int flags,
                                      const timespec* deadline) {
    return transfer(ring, data, bytes, flags, deadline, false);
}

extern "C" int tunix_ring_close(tunix_ring* ring, int producer) {
    if (!valid(ring) || (producer != 0 && producer != 1))
        return int(failure(EINVAL));
    auto& header = *static_cast<Header*>(ring->storage);
    auto& cursor = producer ? header.producer : header.consumer;
    __atomic_store_n(&cursor.closed, 1, __ATOMIC_RELEASE);
    notify(cursor);
    return 0;
}
