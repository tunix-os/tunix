// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <cmath>
#include <cstdint>
#include <cstring>
#include <cassert>
extern "C" double tested_modf(double, double*);

static uint64_t bits(double value) {
    uint64_t result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

int main() {
    // Compare raw IEEE values against the host C library, including subnormals,
    // signs, infinities and NaNs. Use a fixed stream for reproducibility.
    uint64_t state = 0x78abcdef12345690ull;
    for (unsigned i = 0; i < 100000; ++i) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        double input, expected_integer, actual_integer;
        std::memcpy(&input, &state, sizeof(input));
        const double expected = std::modf(input, &expected_integer);
        const double actual = tested_modf(input, &actual_integer);
        if (std::isnan(input)) {
            assert(std::isnan(actual) && std::isnan(actual_integer));
        } else {
            assert(bits(expected) == bits(actual));
            assert(bits(expected_integer) == bits(actual_integer));
        }
    }
}
