// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_policy.hpp>
#include <kernel/x86_features.hpp>
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace kernel::x86;

static void flush_geometry() {
    alignas(4096) char page[4096]{};
    for (unsigned reported : {0, 4, 8, 16, 24, 32, 64, 128, 256, 512, 1024}) {
        const unsigned line = reported < 8 || reported == 24 ? 8 : reported;
        for (size_t start = 0; start < sizeof(page); ++start) {
            const auto rest = sizeof(page) - start;
            const size_t lengths[] = {0, 1, 2, 7, line - 1, line, line + 1, rest / 3, rest};
            for (size_t bytes : lengths) {
                if (bytes > rest)
                    continue;
                size_t next = start / line;
                const auto covered =
                    detail::flush_lines(page + start, bytes, reported, [&](const char* operand) {
                        assert(operand >= page + start && operand < page + start + bytes);
                        assert(size_t(operand - page) / line == next++);
                    });
                const size_t count = bytes ? (start + bytes - 1) / line - start / line + 1 : 0;
                assert(next == start / line + count && covered == count * line);
            }
        }
    }
}

// Remove every required bit independently. Optional AVX-512 must not affect
// admission, and CPU-mask boundary counts must avoid undefined shifts.
int main() {
    flush_geometry();
    const InstructionFeatures baseline{
        baseline_one_c,      baseline_one_d,      baseline_seven_b,         baseline_seven_c,
        baseline_extended_c, baseline_extended_d, baseline_xsave_components};
    assert(supports_baseline(baseline));
    assert(baseline.one_c & (1u << 22)); // MOVBE is legal in admitted GPR-only code.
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
