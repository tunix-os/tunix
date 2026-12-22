// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../../include/tunix/crypto/sha256.hpp"

#ifdef TUNIX_SHA256_KERNEL
#include <kernel/cpu.hpp>
#include <kernel/memory.hpp>
#include <kernel/preempt.hpp>
#include <kernel/sha256.hpp>

namespace {
bool admitted;
}

void kernel::crypto::enable_sha256() {
    // SHA and SSSE3 are mandatory on every CPU. This gates the kernel's
    // register borrowing protocol, not a second CPUID check per message.
    __atomic_store_n(&admitted, true, __ATOMIC_RELEASE);
}

extern "C" void tunix_sha256_ni_preserve(uint32_t*, const uint8_t*, size_t, const uint32_t*);
#elif defined(TUNIX_SHA256_USER)
extern "C" void tunix_sha256_ni(uint32_t*, const uint8_t*, size_t, const uint32_t*);
#endif

namespace tunix::crypto {
namespace {
// Keep the stores observable under LTO without forcing one store per byte.
template <class T> void wipe(T& object) {
    __builtin_memset(static_cast<void*>(&object), 0, sizeof(object));
    asm volatile("" : : "m"(object) : "memory");
}

alignas(16) constexpr uint32_t k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#ifndef TUNIX_SHA256_USER
uint32_t r(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}

void scalar_block(uint32_t* s, const uint8_t* p) {
    uint32_t w[64];
    for (unsigned i = 0; i < 16; ++i)
        w[i] = uint32_t(p[i * 4]) << 24 | uint32_t(p[i * 4 + 1]) << 16 |
               uint32_t(p[i * 4 + 2]) << 8 | p[i * 4 + 3];
    for (unsigned i = 16; i < 64; ++i)
        w[i] = w[i - 16] + (r(w[i - 15], 7) ^ r(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] +
               (r(w[i - 2], 17) ^ r(w[i - 2], 19) ^ (w[i - 2] >> 10));
    auto a = s[0], b = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
    for (unsigned i = 0; i < 64; ++i) {
        const auto t = h + (r(e, 6) ^ r(e, 11) ^ r(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
        const auto u = (r(a, 2) ^ r(a, 13) ^ r(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t;
        d = c;
        c = b;
        b = a;
        a = t + u;
    }
    s[0] += a;
    s[1] += b;
    s[2] += c;
    s[3] += d;
    s[4] += e;
    s[5] += f;
    s[6] += g;
    s[7] += h;
    wipe(w);
}
#endif

// Call only with a nonempty run of complete blocks. In the kernel the
// input must be resident for the entire call. Never borrow across a fault.
void blocks(uint32_t* state, const uint8_t* data, size_t count) {
#ifdef TUNIX_SHA256_USER
    tunix_sha256_ni(state, data, count, k);
#else
#ifdef TUNIX_SHA256_KERNEL
    if (__atomic_load_n(&admitted, __ATOMIC_ACQUIRE)) {
        // Limit preemption deferral to one page of work, independently of
        // message length. IRQs remain enabled when the caller permits them.
        constexpr size_t batch = kernel::memory::page_size / sizeof(Sha256::buffer);
        while (count) {
            kernel::preempt::Guard guard;
            const auto& cpu = kernel::x86::current_cpu();
            if (cpu.interrupt_depth || cpu.draining_work)
                break;
            const size_t part = count < batch ? count : batch;
            tunix_sha256_ni_preserve(state, data, part, k);
            data += part * sizeof(Sha256::buffer);
            count -= part;
        }
    }
#endif
    while (count) {
        scalar_block(state, data);
        data += sizeof(Sha256::buffer);
        --count;
    }
#endif
}
}

void Sha256::init() {
    const uint32_t initial[]{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                             0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    for (unsigned i = 0; i < 8; ++i)
        state[i] = initial[i];
    bytes = 0;
}

void Sha256::update(const void* pointer, size_t length) {
    if (!length)
        return;
    const auto* p = static_cast<const uint8_t*>(pointer);
    const size_t used = bytes % sizeof(buffer);
    bytes += length;
    if (used) {
        const auto space = sizeof(buffer) - used;
        if (length < space) {
            __builtin_memcpy(buffer + used, p, length);
            return;
        }
        __builtin_memcpy(buffer + used, p, space);
        blocks(state, buffer, 1);
        p += space;
        length -= space;
    }

    // The compression functions accept unaligned input. Only a partial
    // block needs to survive the call and must be copied into the context.
    const size_t count = length / sizeof(buffer);
    if (count)
        blocks(state, p, count);
    if (const size_t tail = length % sizeof(buffer))
        __builtin_memcpy(buffer, p + count * sizeof(buffer), tail);
}

void Sha256::finish(uint8_t output[32]) {
    // Append the original bit length in big endian. If the marker consumes
    // any of the last eight bytes, the length belongs in a second block.
    const uint64_t bits = __builtin_bswap64(bytes * 8);
    constexpr size_t end = sizeof(buffer) - sizeof(bits);
    size_t used = bytes % sizeof(buffer);
    buffer[used++] = 0x80;
    if (used > end) {
        __builtin_memset(buffer + used, 0, sizeof(buffer) - used);
        blocks(state, buffer, 1);
        used = 0;
    }
    __builtin_memset(buffer + used, 0, end - used);
    __builtin_memcpy(buffer + end, &bits, sizeof(bits));
    blocks(state, buffer, 1);
    for (unsigned i = 0; i < 8; ++i) {
        const auto word = __builtin_bswap32(state[i]);
        __builtin_memcpy(output + i * sizeof(word), &word, sizeof(word));
    }
    wipe(*this);
}
}
