#pragma once
#include <stdint.h>

namespace kernel::sched {
// Fixed admission-size bitmap. Compiles to pairs of scalar GPR operations;
// each half uses the baseline bit-scan instructions, never SIMD or libatomic.
using TaskMask = unsigned __int128;

constexpr TaskMask task_bit(unsigned index) {
    return TaskMask(1) << index;
}

inline unsigned task_first(TaskMask mask) {
    const auto low = uint64_t(mask);
    return low ? unsigned(__builtin_ctzll(low))
               : 64 + unsigned(__builtin_ctzll(uint64_t(mask >> 64)));
}

constexpr TaskMask task_bits(unsigned count) {
    return count == 128 ? ~TaskMask(0) : task_bit(count) - 1;
}
}
