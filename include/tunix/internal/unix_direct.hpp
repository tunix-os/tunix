// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

// Byte lanes have one publishing endpoint and one consuming endpoint. No
// peer-writable byte ever supplies an address, permission or allocation size.
// The same protocol is used by libc, the transport and concurrency tests.
namespace tunix::local {
constexpr uint64_t valid = UINT64_C(1) << 63;
constexpr uint64_t stop = valid >> 1;
constexpr uint64_t busy = valid >> 2;
constexpr uint64_t mask = busy - 1;
constexpr unsigned page_shift = 12;
constexpr unsigned page = 1u << page_shift;
// A 32-bit socket buffer can require at most 2^32 bytes of address space.
// Extent 0 is one page. Each following extent doubles the available window.
constexpr unsigned extents = 32 - page_shift + 1;

inline uint64_t load(const uint64_t& word) {
    return __atomic_load_n(&word, __ATOMIC_ACQUIRE);
}

inline uint32_t load(const uint32_t& word) {
    return __atomic_load_n(&word, __ATOMIC_ACQUIRE);
}

constexpr uint64_t distance(uint64_t head, uint64_t tail) {
    return (tail - head) & mask;
}

constexpr uint64_t advance(uint64_t word, unsigned bytes) {
    return (word & ~mask) | ((word + bytes) & mask);
}

/** A thread may claim only its own endpoint's cursor. A kernel handoff
 * interrupts publication without waiting for an untrusted, stopped or
 * signal-interrupted task. Closed mappings read zero, never an initial cursor.
 */
struct alignas(64) Cursor {
    uint64_t position;
    uint32_t demand;              // Retry a pressured window at its next empty boundary.
    // Read-side hints occupy old padding. Only the local libc reader
    // holding the cursor touches them. No semantics depend on their values.
    uint16_t interval, skip;
    uint64_t calls, bytes, kicks; // Diagnostics only. The kernel never trusts them.

    bool acquire(uint64_t& start) {
        start = load(position);
        return (start & ~mask) == valid &&
               __atomic_compare_exchange_n(&position, &start, start | busy, false, __ATOMIC_ACQUIRE,
                                           __ATOMIC_RELAXED);
    }

    void cancel() {
        __atomic_fetch_and(&position, ~busy, __ATOMIC_RELEASE);
    }

    bool publish(uint64_t start, unsigned count) {
        auto claim = start | busy;
        if (!__atomic_compare_exchange_n(&position, &claim, advance(start, count), false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            cancel();
            return false;
        }
        return true;
    }

    // Only the kernel can grant authority. These interlocks serialize
    // cooperating callers. Treat every observed position as untrusted.
    uint64_t freeze() {
        return __atomic_fetch_or(&position, stop, __ATOMIC_ACQ_REL);
    }

    void thaw() {
        __atomic_fetch_and(&position, ~stop, __ATOMIC_RELEASE);
    }
};

// Keep pre-existing peers compatible even when just one endpoint upgrades.
static_assert(sizeof(Cursor) == 64 && offsetof(Cursor, calls) == 16);

struct Progress {
    Cursor produced;
    Cursor consumed;
};

struct alignas(64) Interest {
    uint32_t poll_read, poll_write, readers, writers;
    uint32_t sealed, limit, nonblocking;
};

/// Read-only for both clients. Registers belong to a single connection.
struct Signals {
    Interest end[2];
};

/// Address of every extent is local to this binding and published only by
/// the kernel. A new mask becomes visible only at an empty stream boundary.
struct Window {
    uintptr_t address[extents];
    uint64_t capacity;
};

struct View {
    uint32_t open, side;
    uint64_t identity;
    uintptr_t local, remote, signals;
    Window transmit, receive;
    uint32_t active, can_transfer, can_poll;
};

static_assert(sizeof(View) <= page && sizeof(Progress) <= page && sizeof(Signals) <= page);

constexpr uint64_t start_offset(unsigned extent) {
    return extent ? uint64_t(page) << (extent - 1) : 0;
}

constexpr uint64_t extent_bytes(unsigned extent) {
    return extent ? start_offset(extent) : page;
}

/** Iterate a bounded, wrapping span without forming an unchecked VA from a
 * peer cursor. The extent index follows the address bit, never a peer tag. */
template <class Part> bool visit(uint64_t position, unsigned count, uint64_t capacity, Part part) {
    if (capacity < page || capacity > (UINT64_C(1) << 32) || (capacity & (capacity - 1)) ||
        count > capacity)
        return false;
    unsigned done = 0;
    while (done < count) {
        const auto offset = (position + done) & (capacity - 1);
        const unsigned index = offset < page ? 0 : 64u - __builtin_clzll(offset) - page_shift;
        const auto within = offset - start_offset(index);
        const auto available = extent_bytes(index) - within;
        const auto n = available < count - done ? unsigned(available) : count - done;
        if (!part(index, size_t(within), done, n))
            return false;
        done += n;
    }
    return true;
}
} // namespace tunix::local
