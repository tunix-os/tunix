#pragma once
#include <stdint.h>

namespace kernel::account {
// One writer (the owning CPU with interrupts masked). Every shared field is
// atomic: a sequence retry must not introduce C++ data races. Readers are bounded.
struct alignas(64) Execution {
    uint64_t sequence = 0, elapsed = 0, start = 0;

    void begin(uint64_t now) {
        __atomic_add_fetch(&sequence, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&start, now, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&sequence, 1, __ATOMIC_SEQ_CST);
    }

    void end(uint64_t now) {
        __atomic_add_fetch(&sequence, 1, __ATOMIC_SEQ_CST);
        const auto began = __atomic_load_n(&start, __ATOMIC_SEQ_CST);
        const auto old = __atomic_load_n(&elapsed, __ATOMIC_SEQ_CST);
        __atomic_store_n(&elapsed, old + (now >= began ? now - began : 0), __ATOMIC_SEQ_CST);
        __atomic_store_n(&start, 0, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&sequence, 1, __ATOMIC_SEQ_CST);
    }

    bool read(uint64_t now, uint64_t& result) const {
        for (unsigned retry = 0; retry < 8; ++retry) {
            const auto before = __atomic_load_n(&sequence, __ATOMIC_SEQ_CST);
            if (before & 1)
                continue;
            const auto total = __atomic_load_n(&elapsed, __ATOMIC_SEQ_CST);
            const auto began = __atomic_load_n(&start, __ATOMIC_SEQ_CST);
            if (before == __atomic_load_n(&sequence, __ATOMIC_SEQ_CST)) {
                result = total + (began && now >= began ? now - began : 0);
                return true;
            }
        }
        return false;
    }
};
}
