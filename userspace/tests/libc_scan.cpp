// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <float.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* label) {
    if (!value) {
        write(2, "libc scan: FAILED ", 18);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(99);
    }
}
}

extern "C" void libc_scan_tests() {
    char* end;
    check(strtod(" \t-12.5e2!", &end) == -1250 && *end == '!', "decimal and suffix");
    check(strtof("0x1.8p+2!", &end) == 6 && *end == '!', "hexadecimal");
    check(strtold("0.03125", &end) == 1.0L / 32 && !*end, "long double");
    check(strtod("1e+", &end) == 1 && *end == 'e', "incomplete exponent");
    check(__builtin_isinf(strtod("-infinity!", &end)) && *end == '!', "infinity");
    check(__builtin_isnan(strtod("nan(payload)!", &end)) && *end == '!', "NaN payload");
    errno = 0;
    check(__builtin_isinf(strtod("1e99999", &end)) && errno == ERANGE, "overflow");
    errno = 0;
    const auto small = strtod("-1e-99999", &end);
    check(small == 0 && __builtin_signbit(small) && errno == ERANGE, "signed underflow");
    check(strtod("0x1p-1074", &end) == 0x1p-1074, "double minimum subnormal");
    check(strtof("0x1p-149", &end) == 0x1p-149f, "float minimum subnormal");
    uint16_t control, downward;
    uint32_t mxcsr, down_mxcsr;
    asm volatile("fnstcw %0" : "=m"(control));
    asm volatile("stmxcsr %0" : "=m"(mxcsr));
    downward = (control & ~0xc00) | 0x400;
    down_mxcsr = (mxcsr & ~0x6000) | 0x2000;
    asm volatile("fldcw %0" : : "m"(downward));
    asm volatile("ldmxcsr %0" : : "m"(down_mxcsr));
    const auto rounded = strtof("1.401298464324817e-45", &end);
    asm volatile("fldcw %0" : : "m"(control));
    asm volatile("ldmxcsr %0" : : "m"(mxcsr));
    check(rounded == 0 && !__builtin_signbit(rounded), "directed-rounding zero sign");

    auto* mapping =
        static_cast<char*>(mmap(nullptr, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(mapping != MAP_FAILED && !mprotect(mapping, 4096, PROT_READ | PROT_WRITE),
          "guard mapping");
    const char* probes[] = {"", "-", "0x", "1e+", "nan(", "nan", "inf", "0x1p-1074", "123.5"};
    for (auto* probe : probes) {
        const size_t bytes = strlen(probe) + 1;
        char* input = mapping + 4096 - bytes;
        memcpy(input, probe, bytes);
        strtod(input, &end);
        check(end >= input && end < mapping + 4096, "guarded input end pointer");
    }
    check(!munmap(mapping, 8192), "release guard");
    char buffer[64];
    uint64_t state = 0x123456789abcdef;
    for (unsigned i = 0; i < 1000; ++i) {
        state = state * 6364136223846793005ull + 1;
        double value, parsed;
        memcpy(&value, &state, sizeof(value));
        if (!__builtin_isfinite(value)) {
            continue;
        }
        check(snprintf(buffer, sizeof(buffer), "%.17g", value) > 0, "format round trip");
        parsed = strtod(buffer, &end);
        uint64_t bits;
        memcpy(&bits, &parsed, sizeof(bits));
        check(bits == state && !*end, "double decimal round trip");
    }
    const char marker[] = "userspace: libc floating conversions passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif
