// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Host-only local algorithm measurement; this does not measure service or NIC costs.
#include "userspace/services/network/internet/wire.hpp"
#include <chrono>
#include <stdio.h>

__attribute__((noinline)) uint16_t sum(const uint8_t* bytes, size_t count) {
    asm volatile("" : : "r"(bytes) : "memory");
    return network::internet::checksum({bytes, count});
}

int main() {
    uint8_t bytes[65536];
    for (unsigned i = 0; i < sizeof(bytes); ++i)
        bytes[i] = uint8_t(i * 71 + 13);
    for (auto size : {64u, 256u, 1024u, 1500u, 8192u, 65535u}) {
        uint64_t result = 0;
        const unsigned iterations = 100000000 / size;
        auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < iterations; ++i)
            result += sum(bytes + (i & 1), size);
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count();
        printf("checksum avx2=%u bytes=%u ns=%.2f oracle_sum=%llu\n",
               unsigned(TUNIX_NETWORK_CHECKSUM_AVX2), size, double(ns) / iterations,
               (unsigned long long)result);
    }
}
