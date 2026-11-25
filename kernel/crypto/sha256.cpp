#include "../../include/tunix/crypto/sha256.hpp"

namespace tunix::crypto {
namespace {
void wipe(void* data, size_t length) {
    auto* bytes = static_cast<volatile uint8_t*>(data);
    while (length--)
        *bytes++ = 0;
}

constexpr uint32_t k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

uint32_t r(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}

void block(uint32_t* s, const uint8_t* p) {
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
    wipe(w, sizeof(w));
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
    const auto* p = static_cast<const uint8_t*>(pointer);
    while (length--) {
        buffer[bytes % 64] = *p++;
        if (++bytes % 64 == 0)
            block(state, buffer);
    }
}

void Sha256::finish(uint8_t output[32]) {
    const uint64_t bits = bytes * 8;
    uint8_t one = 0x80, zero = 0;
    update(&one, 1);
    while (bytes % 64 != 56)
        update(&zero, 1);
    uint8_t end[8];
    for (unsigned i = 0; i < 8; ++i)
        end[i] = uint8_t(bits >> (56 - i * 8));
    update(end, 8);
    for (unsigned i = 0; i < 32; ++i)
        output[i] = uint8_t(state[i / 4] >> (24 - (i % 4) * 8));
    wipe(this, sizeof(*this));
}
}
