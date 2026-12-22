// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/owned_array.hpp>

namespace kernel::x86 {
/** Runtime-sized CPU membership. Configure once before sharing; desktop-sized
 * sets fit in the object. Mutations from switch and IPI paths never allocate. */
class CpuBitmap {
public:
    CpuBitmap() = default;

    constexpr explicit CpuBitmap(uint64_t first) : first_(first) {}

    bool configure(size_t cpus) {
        const size_t words = cpus / 64 + bool(cpus % 64);
        return words <= 1 || extra_.allocate(words - 1);
    }

    size_t words() const {
        return 1 + extra_.size;
    }

    uint64_t load(size_t n) const {
        return __atomic_load_n(word(n), __ATOMIC_ACQUIRE);
    }

    uint64_t operator[](size_t n) const {
        return n < words() ? load(n) : 0;
    }

    bool contains(unsigned cpu) const {
        return (*this)[cpu / 64] & (uint64_t(1) << (cpu % 64));
    }

    unsigned single_cpu() const {
        unsigned found = UINT32_MAX;
        for (size_t n = 0; n < words(); ++n) {
            const auto bits = load(n);
            if (!bits)
                continue;
            if (found != UINT32_MAX || (bits & (bits - 1)))
                return UINT32_MAX;
            found = unsigned(n * 64 + __builtin_ctzll(bits));
        }
        return found;
    }

    uint64_t drain(size_t n) {
        return __atomic_exchange_n(word(n), uint64_t(0), __ATOMIC_ACQ_REL);
    }

    void store(size_t n, uint64_t value) {
        __atomic_store_n(word(n), value, __ATOMIC_RELAXED);
    }

    void set(unsigned cpu) {
        __atomic_fetch_or(word(cpu / 64), uint64_t(1) << (cpu % 64), __ATOMIC_ACQ_REL);
    }

    void clear(unsigned cpu) {
        __atomic_fetch_and(word(cpu / 64), ~(uint64_t(1) << (cpu % 64)), __ATOMIC_RELEASE);
    }

    bool any() const {
        for (size_t n = 0; n < words(); ++n)
            if (load(n))
                return true;
        return false;
    }

private:
    const uint64_t* word(size_t n) const {
        return n ? &extra_[n - 1] : &first_;
    }

    uint64_t* word(size_t n) {
        return n ? &extra_[n - 1] : &first_;
    }

    uint64_t first_ = 0;
    OwnedArray<uint64_t> extra_;
};
}
