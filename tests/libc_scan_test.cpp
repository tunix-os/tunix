// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <cfenv>
#include <cerrno>
#include <initializer_list>
#include "../userspace/libc/scan_internal.h"

namespace {
unsigned comparisons;

void compare(const char* text, int precision) {
    char *end, *reference_end;
    long double reference;
    if (!precision)
        reference = std::strtof(text, &reference_end);
    else if (precision == 1)
        reference = std::strtod(text, &reference_end);
    else
        reference = std::strtold(text, &reference_end);
    long double value = __tunix_strtox(text, &end, precision);
    if (!precision)
        value = static_cast<float>(value);
    else if (precision == 1)
        value = static_cast<double>(value);
    bool equal = std::isnan(value)
                     ? std::isnan(reference)
                     : value == reference && std::signbit(value) == std::signbit(reference);
    if (!equal || end != reference_end) {
        std::fprintf(stderr, "Mismatch: %s precision=%d native=%La host=%La offsets=%td/%td\n",
                     text, precision, value, reference, end - text, reference_end - text);
        std::abort();
    }
    ++comparisons;
}
}

int main() {
    const char* edges[] = {"",
                           "-",
                           "+",
                           ".",
                           "0x",
                           "0x.",
                           "0x1p",
                           "0x1p-",
                           "0x.8p+1!",
                           "1e+",
                           "  -0tail",
                           "infi",
                           "infinity!",
                           "-inf",
                           "nan",
                           "nan()",
                           "nan(payload)",
                           "nan(payload",
                           "nan(a!)",
                           ".e2",
                           "1e99999",
                           "-1e-99999",
                           "3.4028234663852886e38",
                           "1.1754943508222875e-38",
                           "1.401298464324817e-45",
                           "4.9406564584124654e-324",
                           "2.2250738585072014e-308",
                           "1.7976931348623157e308",
                           "1.00000000000000011102230246251565404236316680908203125",
                           "1.000000059604644775390625",
                           "0x1p-16445",
                           "1.189731495357231765e4932"};
    for (int mode : {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO}) {
        assert(!std::fesetround(mode));
        for (auto* edge : edges)
            for (int precision = 0; precision < 3; ++precision)
                compare(edge, precision);
        uint64_t state = 0x123456789abcdef;
        for (unsigned i = 0; i < 2000; ++i) {
            state = state * 6364136223846793005ull + 1;
            double value;
            std::memcpy(&value, &state, sizeof(value));
            if (!std::isfinite(value))
                continue;
            char buffer[128];
            std::snprintf(buffer, sizeof(buffer), "%.17g", value);
            compare(buffer, 1);
            compare(buffer, 2);
            std::snprintf(buffer, sizeof(buffer), "%a", value);
            compare(buffer, 1);
            uint32_t bits = uint32_t(state);
            float small;
            std::memcpy(&small, &bits, sizeof(small));
            if (!std::isfinite(small))
                continue;
            std::snprintf(buffer, sizeof(buffer), "%.9g", double(small));
            compare(buffer, 0);
        }
    }
    assert(!std::fesetround(FE_TONEAREST));
    std::printf("PASS: %u native floating scanner/host differential cases\n", comparisons);
}
