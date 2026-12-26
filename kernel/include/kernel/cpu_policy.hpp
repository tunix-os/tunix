// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::x86 {
// Common Zen 3/Tiger Lake instruction baseline: x86-64-v3 plus the platform
// facilities used by the kernel and native userspace. OSXSAVE is OS state, not a hardware gate.
struct InstructionFeatures {
    uint32_t one_c, one_d, seven_b, seven_c, extended_c, extended_d;
    uint64_t xsave_components;
    uint32_t xsave_features;
};

// CPUID.1 ECX: SSE3, PCLMUL, SSSE3, FMA, CX16, SSE4.1/4.2, MOVBE, POPCNT, AES,
// XSAVE, AVX, and F16C. OSXSAVE is intentionally not in the mask.
constexpr uint32_t baseline_one_c = (1u << 0) | (1u << 1) | (1u << 9) | (1u << 12) | (1u << 13) |
                                    (1u << 19) | (1u << 20) | (1u << 22) | (1u << 23) | (1u << 25) |
                                    (1u << 26) | (1u << 28) | (1u << 29);

// CPUID.1 EDX: x87, APIC, PAT, CLFLUSH, FXSR, SSE, and SSE2.
constexpr uint32_t baseline_one_d =
    (1u << 0) | (1u << 9) | (1u << 16) | (1u << 19) | (1u << 24) | (1u << 25) | (1u << 26);

// CPUID.7.0 EBX: FSGSBASE, BMI1, AVX2, SMEP, BMI2, INVPCID, ADX, SMAP, CLFLUSHOPT, CLWB, SHA.
constexpr uint32_t baseline_seven_b = (1u << 0) | (1u << 3) | (1u << 5) | (1u << 7) | (1u << 8) |
                                      (1u << 10) | (1u << 19) | (1u << 20) | (1u << 23) |
                                      (1u << 24) | (1u << 29);

// CPUID.7.0 ECX: PKU and CET shadow stacks. OSPKE is OS state.
constexpr uint32_t baseline_seven_c = (1u << 3) | (1u << 7);
constexpr uint64_t baseline_xsave_components = 7 | (1ull << 9);

// CPUID.D.1 EAX: native code can use XSAVEOPT and XSAVEC regardless of the
// kernel's own context-save policy. XSAVES is privileged and stays optional.
constexpr uint32_t baseline_xsave_features = (1u << 0) | (1u << 1);

// Extended CPUID.1 ECX: LAHF/SAHF and ABM/LZCNT.
constexpr uint32_t baseline_extended_c = (1u << 0) | (1u << 5);

// Extended CPUID.1 EDX: SYSCALL, NX, RDTSCP, and long mode.
constexpr uint32_t baseline_extended_d = (1u << 11) | (1u << 20) | (1u << 27) | (1u << 29);

constexpr bool supports_baseline(const InstructionFeatures& f) {
    return (f.one_c & baseline_one_c) == baseline_one_c &&
           (f.one_d & baseline_one_d) == baseline_one_d &&
           (f.seven_b & baseline_seven_b) == baseline_seven_b &&
           (f.seven_c & baseline_seven_c) == baseline_seven_c &&
           (f.extended_c & baseline_extended_c) == baseline_extended_c &&
           (f.extended_d & baseline_extended_d) == baseline_extended_d &&
           (f.xsave_components & baseline_xsave_components) == baseline_xsave_components &&
           (f.xsave_features & baseline_xsave_features) == baseline_xsave_features;
}

// CPU-mask groundwork, without changing scheduling policy or CPU limits.
constexpr uint64_t cpu_bits(unsigned count) {
    return count >= 64 ? UINT64_MAX : (uint64_t(1) << count) - 1;
}

extern "C" void x86_validate_boot_cpu(); // Generic GPR code, before modern C++.
}
