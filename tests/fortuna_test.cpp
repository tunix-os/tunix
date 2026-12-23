// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fortuna.hpp>
#include <openssl/sha.h>
#include <openssl/evp.h>
#include <algorithm>
#include <cassert>
#include <cstring>
#include <cstdio>
#include <chrono>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>
#ifdef TUNIX_SHA256_USER
#include <cpuid.h>
#endif
using namespace kernel::crypto;
using Stream = decltype(&chacha_scalar);

// The assembly reads whole blocks directly. Put the final byte against an
// inaccessible page to catch any read beyond the caller's range, including
// when a fragmented update completes a buffered block.
static void check_sha_boundaries() {
    const auto page = size_t(sysconf(_SC_PAGESIZE));
    auto* data = static_cast<uint8_t*>(
        mmap(nullptr, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(data != MAP_FAILED && mprotect(data + page, page, PROT_NONE) == 0);
    for (size_t i = 0; i < page; ++i)
        data[i] = uint8_t(i * 37);
    for (size_t length :
         {size_t(0), size_t(55), size_t(56), size_t(63), size_t(64), size_t(65), page - 1, page}) {
        const auto* input = data + page - length;
        uint8_t digest[32], reference[32];
        SHA256(input, length, reference);
        for (size_t chunk : {1, 7, 63, 64, 65, 127, 4096}) {
            Sha256 hash;
            hash.init();
            for (size_t at = 0; at < length; at += chunk) {
                hash.update(input + at, std::min(chunk, length - at));
                hash.update(nullptr, 0);
            }
            hash.finish(digest);
            assert(!memcmp(digest, reference, sizeof(digest)));
            const uint8_t clear[sizeof(hash)]{};
            assert(!memcmp(&hash, clear, sizeof(hash)));
        }
    }
    assert(munmap(data, page * 2) == 0);
}

int main(int argc, char**) {
#ifdef TUNIX_SHA256_USER
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & bit_SSSE3) ||
        !__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(b & bit_SHA)) {
        puts("SKIP: host lacks SHA-NI or SSSE3");
        return 0;
    }
#endif
    check_sha_boundaries();
    uint8_t input[8192], digest[32], reference[32], key[32]{};
    for (unsigned i = 0; i < sizeof(input); ++i)
        input[i] = uint8_t(i * 37);
    for (size_t n = 0; n <= sizeof(input); ++n) {
        Sha256 h;
        h.init();
        h.update(input, n / 2);
        h.update(input + n / 2, n - n / 2);
        h.finish(digest);
        SHA256(input, n, reference);
        assert(!memcmp(digest, reference, 32));
    }
    const Stream implementations[]{chacha_scalar, chacha_avx2, chacha_avx512};
    unsigned available = 1;
    if (__builtin_cpu_supports("avx2"))
        available = __builtin_cpu_supports("avx512f") ? 3 : 2;
    uint8_t output[4096], expected[4096], zero[4096]{};
    auto* cipher = EVP_CIPHER_CTX_new();
    assert(cipher);
    for (unsigned n = 1; n <= 4096; n += 17) {
        uint8_t iv[16]{};
        iv[0] = 7;
        int length = 0;
        assert(EVP_EncryptInit_ex(cipher, EVP_chacha20(), nullptr, key, iv) == 1);
        assert(EVP_EncryptUpdate(cipher, expected, &length, zero, n) == 1 && length == int(n));
        for (unsigned i = 0; i < available; ++i) {
            implementations[i](key, {7, 0}, output, n);
            assert(!memcmp(output, expected, n));
        }
    }
    // An unaligned key and output catch accidental word-alignment assumptions.
    // Include mixed wide + narrow batches and the first byte of a scalar tail.
    uint8_t iv[16]{}, guarded[4098];
    int generated;
    assert(EVP_EncryptInit_ex(cipher, EVP_chacha20(), nullptr, input + 1, iv) == 1);
    assert(EVP_EncryptUpdate(cipher, expected, &generated, zero, sizeof(zero)) == 1 &&
           generated == sizeof(zero));
    auto check_output = [&](Stream stream) {
        for (const unsigned n : {0, 1, 63, 64, 65, 511, 512, 513, 1023, 1024, 1025, 1535, 1536,
                                 1537, 2047, 2048, 2049, 4095, 4096}) {
            memset(guarded, 0xa5, sizeof(guarded));
            stream(input + 1, {}, guarded + 1, n);
            assert(!memcmp(guarded + 1, expected, n));
            assert(guarded[0] == 0xa5 && guarded[n + 1] == 0xa5);
            wipe(guarded + 1, n);
            assert(!memcmp(guarded + 1, zero, n));
            assert(guarded[0] == 0xa5 && guarded[n + 1] == 0xa5);
        }
    };
    for (unsigned i = 0; i < available; ++i)
        check_output(implementations[i]);
    // The generator rekeys in place, with the old key also serving as input.
    memcpy(guarded + 1, input + 1, 32);
    chacha_scalar(guarded + 1, {}, guarded + 1, 32);
    assert(!memcmp(guarded + 1, expected, 32));
    EVP_CIPHER_CTX_free(cipher);
    for (auto counter : {Counter{UINT64_MAX - 3, 0}, Counter{0xffffffff - 3, 9}}) {
        chacha_scalar(key, counter, expected, 4096);
        for (unsigned i = 1; i < available; ++i) {
            implementations[i](key, counter, output, 4096);
            assert(!memcmp(output, expected, 4096));
        }
    }
    Counter exhausted{UINT64_MAX, UINT64_MAX};
    assert(!exhausted.add(1));
    Fortuna f;
    f.initialize();
    FortunaOutput ticket;
    assert(!f.ready() && !f.reserve(32, ticket));
    f.event(0, 0, input, 64);
    assert(!f.reseed(1, false));
    assert(!f.ready());
    assert(f.reseed(1, true) && f.ready());
    // Independent FreeBSD first-reseed formula: H(H(zeros || H(H(event)))).
    uint8_t event[72]{}, pool[32], second[32], seed[96]{};
    memcpy(event + 8, input, 64);
    SHA256(event, sizeof(event), pool);
    SHA256(pool, 32, second);
    memcpy(seed + 64, second, 32);
    SHA256(seed, sizeof(seed), pool);
    SHA256(pool, 32, reference);
    assert(f.reserve(32, ticket) && !memcmp(ticket.key, reference, 32));
    assert(ticket.counter.low == 1 && ticket.counter.high == 0);
    chacha_scalar(ticket.key, ticket.counter, expected, 32);
    assert(f.reserve(32, ticket));
    chacha_scalar(ticket.key, ticket.counter, output, 32);
    assert(memcmp(output, expected, 32));
    f.event(0, 2, input, 64);
    assert(!f.reseed(99999999, true));
    assert(f.reseed(100000001, true));
    assert(!f.reserve(4097, ticket));
    // Independent pool/reseed model using the host hash/cipher, across all
    // pool-selection boundaries reachable in 64 reseeds. Each comparison also
    // checks the global rekey performed after the previous reservation.
    Fortuna schedule;
    schedule.initialize();
    std::vector<uint8_t> pools[32];
    uint8_t model_key[32]{};
    Counter model_counter{};
    cipher = EVP_CIPHER_CTX_new();
    assert(cipher);
    for (unsigned round = 1; round <= 64; ++round) {
        const uint64_t timestamp = round;
        for (unsigned pool_number = 0; pool_number < 32; ++pool_number) {
            schedule.event(pool_number, timestamp, input + pool_number, 64);
            auto& pool_bytes = pools[pool_number];
            const auto* time_bytes = reinterpret_cast<const uint8_t*>(&timestamp);
            pool_bytes.insert(pool_bytes.end(), time_bytes, time_bytes + 8);
            pool_bytes.insert(pool_bytes.end(), input + pool_number, input + pool_number + 64);
        }
        std::vector<uint8_t> material(64, 0);
        if (round > 1)
            material.insert(material.end(), model_key, model_key + 32);
        for (unsigned pool_number = 0; pool_number < 32 && !(round % (1ull << pool_number));
             ++pool_number) {
            auto& pool_bytes = pools[pool_number];
            SHA256(pool_bytes.data(), pool_bytes.size(), digest);
            SHA256(digest, 32, reference);
            material.insert(material.end(), reference, reference + 32);
            pool_bytes.clear();
        }
        SHA256(material.data(), material.size(), digest);
        SHA256(digest, 32, model_key);
        assert(model_counter.add(1));
        assert(schedule.reseed(uint64_t(round) * 100000001, true));
        assert(schedule.reserve(120, ticket));
        assert(!memcmp(model_key, ticket.key, 32));
        assert(ticket.counter.low == model_counter.low &&
               ticket.counter.high == model_counter.high);
        assert(model_counter.add(2));
        int written;
        assert(EVP_EncryptInit_ex(cipher, EVP_chacha20(), nullptr, model_key,
                                  reinterpret_cast<uint8_t*>(&model_counter)) == 1);
        assert(EVP_EncryptUpdate(cipher, model_key, &written, zero, 32) == 1 && written == 32);
        assert(model_counter.add(1));
    }
    EVP_CIPHER_CTX_free(cipher);
    wipe(&ticket, sizeof(ticket));
    puts("Fortuna SHA-256/ChaCha differential, SIMD, reseed and counter tests passed");
    if (argc < 2)
        return 0; // Explicit opt-in; timing never runs with the host test suite.
    for (size_t size : {size_t(256), size_t(512), size_t(1024), size_t(4096)}) {
        for (unsigned i = 0; i < available; ++i) {
            auto begin = std::chrono::steady_clock::now();
            for (unsigned j = 0; j < 10000; ++j)
                implementations[i](key, {j, 0}, output, size);
            auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - begin)
                               .count();
            printf("crypto,%u,%zu,%lld\n", i, size, (long long)elapsed / 10000);
        }
    }
}
