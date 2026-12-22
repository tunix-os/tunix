// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/xstate.hpp>
#include <cassert>
#include <cstdio>

extern "C" {
uint32_t x86_xstate_mode = 3;
uint64_t x86_xstate_mask = 3;
}

// Run real save/restore instructions only when both hardware and the host OS
// allow them. A capability skip is reported separately from execution coverage.
int main() {
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 27))) {
        std::puts("SKIP: host OSXSAVE unavailable");
        return 0;
    }
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0xd), "c"(1));
    if (!(a & 2)) {
        std::puts("SKIP: host XSAVEC unavailable");
        return 0;
    }
    uint32_t low, high;
    asm volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    x86_xstate_mask = low & 7;
    assert((x86_xstate_mask & 3) == 3);
    alignas(64) uint8_t image[4096]{};
    alignas(64) uint8_t observed[4096]{};
    alignas(16) uint8_t pattern[16]{0x11, 0x22, 0x33, 0x44};
    asm volatile("movdqu %0,%%xmm0" : : "m"(pattern) : "xmm0");
    x86_xstate_save_full(image);
    uint64_t compacted = 0;
    for (unsigned i = 0; i < 8; ++i)
        compacted |= uint64_t(image[520 + i]) << (8 * i);
    assert(compacted == ((1ull << 63) | x86_xstate_mask));
    asm volatile("pxor %%xmm0,%%xmm0" : : : "xmm0");
    x86_xstate_restore(image);
    x86_xstate_save_full(observed);
    for (unsigned i = 0; i < 16; ++i)
        assert(observed[160 + i] == pattern[i]);
    x86_xstate_save(image);
    x86_xstate_restore(image);
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    if ((c & (1u << 4)) && (low & (1u << 9))) {
        const auto original = kernel::x86::xstate::read_pkru();
        // Only alter key 15; all host test storage retains its ordinary key.
        const auto pattern_pkru = original ^ (3u << 30);
        for (uint32_t mode = 0; mode <= 3; ++mode) {
            if (mode == 2) {
                asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0xd), "c"(1));
                if (!(a & 1))
                    continue;
            }
            x86_xstate_mode = mode;
            x86_xstate_mask = (low & 7) | (1ull << 9);
            kernel::x86::xstate::write_pkru(pattern_pkru);
            x86_xstate_save_full(image);
            kernel::x86::xstate::write_pkru(original);
            x86_xstate_restore(image);
            assert(kernel::x86::xstate::read_pkru() == pattern_pkru);
            x86_xstate_save(image);
            kernel::x86::xstate::write_pkru(original);
            x86_xstate_restore(image);
            assert(kernel::x86::xstate::read_pkru() == pattern_pkru);
            kernel::x86::xstate::write_pkru(original);
        }
        std::puts(
            "PASS: real PKRU preservation with FXSAVE, XSAVE, XSAVEOPT (if available), XSAVEC");
    } else {
        std::puts("SKIP: host PKRU state unavailable");
    }
    std::puts("PASS: real host XSAVEC full/persistent save and XRSTOR compacted image");
}
