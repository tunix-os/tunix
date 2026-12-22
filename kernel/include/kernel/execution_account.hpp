// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::account {
// One writer (the owning CPU with interrupts masked). Every shared field is
// atomic: a sequence retry must not introduce C++ data races. Readers are bounded.
// A release fence after the odd sequence orders it before data stores. A reader's
// acquire fence after data loads pairs with it if any new data was observed,
// forcing the final sequence check to see that publication or a later one.
// The even release/acquire pair publishes completed snapshots. Single-writer
// ownership avoids locked RMW instructions on these frequent x86 paths.
inline void begin_publication(uint64_t& sequence) {
    __atomic_store_n(&sequence, __atomic_load_n(&sequence, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

inline void end_publication(uint64_t& sequence) {
    __atomic_store_n(&sequence, __atomic_load_n(&sequence, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
}

struct alignas(64) Execution {
    uint64_t sequence = 0, elapsed = 0, start = 0;

    void begin(uint64_t now) {
        begin_publication(sequence);
        __atomic_store_n(&start, now, __ATOMIC_RELAXED);
        end_publication(sequence);
    }

    void end(uint64_t now) {
        begin_publication(sequence);
        const auto began = __atomic_load_n(&start, __ATOMIC_RELAXED);
        const auto old = __atomic_load_n(&elapsed, __ATOMIC_RELAXED);
        __atomic_store_n(&elapsed, old + (now >= began ? now - began : 0), __ATOMIC_RELAXED);
        __atomic_store_n(&start, 0, __ATOMIC_RELAXED);
        end_publication(sequence);
    }

    bool read(uint64_t now, uint64_t& result) const {
        for (unsigned retry = 0; retry < 8; ++retry) {
            const auto before = __atomic_load_n(&sequence, __ATOMIC_ACQUIRE);
            if (before & 1)
                continue;
            const auto total = __atomic_load_n(&elapsed, __ATOMIC_RELAXED);
            const auto began = __atomic_load_n(&start, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (before == __atomic_load_n(&sequence, __ATOMIC_RELAXED)) {
                result = total + (began && now >= began ? now - began : 0);
                return true;
            }
        }
        return false;
    }
};
// CPU-local mode accounting. Inactive is not a time bucket: it freezes a
// descheduled thread/process shard. CPU timelines use idle instead. Emergency
// IST handlers must never enter this single-writer publication protocol.
enum class Mode : uint64_t { user, kernel, irq, idle, inactive };

// Cold-path usage aggregation. Overflow is sticky, so collection never wraps
// a parent's accumulated CPU time into an apparently small valid measurement.
struct Usage {
    uint64_t user = 0, kernel = 0;
    bool overflow = false;

    void add(const Usage& other) {
        overflow = overflow || other.overflow || UINT64_MAX - user < other.user ||
                   UINT64_MAX - kernel < other.kernel;
        if (!overflow) {
            user += other.user;
            kernel += other.kernel;
        }
    }
};

struct Times {
    uint64_t user = 0, kernel = 0, irq = 0, idle = 0;
};

struct alignas(64) Timeline {
    uint64_t sequence = 0, start = 0;
    Mode mode = Mode::inactive;
    uint64_t elapsed[4]{};

    Mode change(Mode next, uint64_t now) {
        begin_publication(sequence);
        const auto old = __atomic_load_n(&mode, __ATOMIC_RELAXED);
        const auto began = __atomic_load_n(&start, __ATOMIC_RELAXED);
        if (old != Mode::inactive) {
            auto& bucket = elapsed[static_cast<unsigned>(old)];
            const auto total = __atomic_load_n(&bucket, __ATOMIC_RELAXED);
            __atomic_store_n(&bucket, total + (now >= began ? now - began : 0), __ATOMIC_RELAXED);
        }
        __atomic_store_n(&start, now, __ATOMIC_RELAXED);
        __atomic_store_n(&mode, next, __ATOMIC_RELAXED);
        end_publication(sequence);
        return old;
    }

    bool read(uint64_t now, Times& out) const {
        for (unsigned retry = 0; retry < 8; ++retry) {
            const auto before = __atomic_load_n(&sequence, __ATOMIC_ACQUIRE);
            if (before & 1)
                continue;
            uint64_t values[4];
            for (unsigned i = 0; i < 4; ++i)
                values[i] = __atomic_load_n(&elapsed[i], __ATOMIC_RELAXED);
            const auto began = __atomic_load_n(&start, __ATOMIC_RELAXED);
            const auto active = __atomic_load_n(&mode, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (before != __atomic_load_n(&sequence, __ATOMIC_RELAXED))
                continue;
            if (active != Mode::inactive && now >= began)
                values[static_cast<unsigned>(active)] += now - began;
            out = {values[0], values[1], values[2], values[3]};
            return true;
        }
        return false;
    }
};
}
