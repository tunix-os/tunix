// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace network {
/** Provider-wide byte accounting with owner-local allocation and reclamation. */
class ByteBudget {
    uint64_t limit_, used_{};

public:
    explicit ByteBudget(uint64_t limit) : limit_(limit) {}

    ByteBudget(const ByteBudget&) = delete;
    ByteBudget& operator=(const ByteBudget&) = delete;

    uint64_t limit() const {
        return __atomic_load_n(&limit_, __ATOMIC_ACQUIRE);
    }

    void limit(uint64_t bytes) {
        __atomic_store_n(&limit_, bytes, __ATOMIC_RELEASE);
    }

    uint64_t used() const {
        return __atomic_load_n(&used_, __ATOMIC_RELAXED);
    }

    /// Admission hint only. A charge still arbitrates with other producers.
    bool available(size_t bytes) const {
        const auto current = used(), maximum = limit();
        return current <= maximum && bytes <= maximum - current;
    }

    bool charge(size_t bytes) {
        auto current = used();
        do {
            const auto maximum = limit();
            if (current > maximum || bytes > maximum - current)
                return false;
        } while (!__atomic_compare_exchange_n(&used_, &current, current + bytes, false,
                                              __ATOMIC_RELAXED, __ATOMIC_RELAXED));
        return true;
    }

    void release(size_t bytes) {
        __atomic_fetch_sub(&used_, bytes, __ATOMIC_RELAXED);
    }
};
}
