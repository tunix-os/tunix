// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_policy.hpp>
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace kernel::x86;

// Remove every required bit independently. Optional AVX-512 must not affect
// admission, and CPU-mask boundary counts must avoid undefined shifts.
int main() {
    const InstructionFeatures baseline{
        baseline_one_c,      baseline_one_d,      baseline_seven_b,         baseline_seven_c,
        baseline_extended_c, baseline_extended_d, baseline_xsave_components};
    assert(supports_baseline(baseline));
    // The userspace compiler baseline permits these crypto instructions.
    assert((baseline.one_c & ((1u << 1) | (1u << 25))) == ((1u << 1) | (1u << 25)));
    assert(baseline.seven_b & (1u << 29));
    for (unsigned field = 0; field < 6; ++field) {
        const uint32_t required[] = {baseline.one_c,   baseline.one_d,      baseline.seven_b,
                                     baseline.seven_c, baseline.extended_c, baseline.extended_d};
        for (unsigned bit = 0; bit < 32; ++bit) {
            if (!(required[field] & (1u << bit)))
                continue;
            auto f = baseline;
            uint32_t* fields[] = {&f.one_c,   &f.one_d,      &f.seven_b,
                                  &f.seven_c, &f.extended_c, &f.extended_d};
            *fields[field] &= ~(1u << bit);
            assert(!supports_baseline(f));
        }
    }
    for (unsigned bit : {0u, 1u, 2u, 9u}) {
        auto missing = baseline;
        missing.xsave_components &= ~(1ull << bit);
        assert(!supports_baseline(missing));
    }
    auto newer = baseline;
    newer.seven_b |= 1u << 16;
    newer.xsave_components = 0x2e7;
    assert(supports_baseline(newer)); // AVX-512 neither required nor rejected.
    newer.xsave_components = 3;
    assert(!supports_baseline(newer));
    assert(cpu_bits(0) == 0 && cpu_bits(16) == 0xffff);
    assert(cpu_bits(32) == UINT32_MAX && cpu_bits(64) == UINT64_MAX);
    std::puts("PASS: CPU baseline admission, optional AVX-512, and CPU masks");
}
