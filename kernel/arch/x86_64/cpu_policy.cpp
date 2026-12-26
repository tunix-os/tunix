// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cpu_policy.hpp>

namespace {
struct Cpuid {
    uint32_t a, b, c, d;
};

Cpuid cpuid(uint32_t leaf, uint32_t subleaf = 0) {
    Cpuid value;
    asm volatile("cpuid"
                 : "=a"(value.a), "=b"(value.b), "=c"(value.c), "=d"(value.d)
                 : "a"(leaf), "c"(subleaf));
    return value;
}

[[noreturn]] void unsupported() {
    // No GS, locks, SIMD, optional instructions, or runtime helpers yet.
    asm volatile("outb %0,%1" : : "a"(uint8_t(0x80)), "Nd"(uint16_t(0x3fb)));
    asm volatile("outb %0,%1" : : "a"(uint8_t(1)), "Nd"(uint16_t(0x3f8)));
    asm volatile("outb %0,%1" : : "a"(uint8_t(0)), "Nd"(uint16_t(0x3f9)));
    asm volatile("outb %0,%1" : : "a"(uint8_t(3)), "Nd"(uint16_t(0x3fb)));
    const char* text =
        "tunix: CPU requires Zen 3/Tiger Lake feature baseline (INVPCID/PKU/SHSTK)\r\n";
    for (; *text; ++text) {
        uint8_t status;
        do {
            asm volatile("inb %1,%0" : "=a"(status) : "Nd"(uint16_t(0x3fd)));
        } while (!(status & 0x20));
        asm volatile("outb %0,%1" : : "a"(uint8_t(*text)), "Nd"(uint16_t(0x3f8)));
    }
    for (;;)
        asm volatile("cli; hlt");
}
}

// Assembly invokes this gate on BSP and AP before any compiler-generated
// BMI/ADX code. Its failure path cannot depend on initialized kernel services.
extern "C" void x86_validate_boot_cpu() {
    if (cpuid(0).a < 0xd || cpuid(0x80000000).a < 0x80000008)
        unsupported();
    const auto one = cpuid(1), seven = cpuid(7), extended = cpuid(0x80000001), state = cpuid(0xd);
    if (!kernel::x86::supports_baseline({one.c, one.d, seven.b, seven.c, extended.c, extended.d,
                                         state.a | uint64_t(state.d) << 32, cpuid(0xd, 1).a}))
        unsupported();
}
