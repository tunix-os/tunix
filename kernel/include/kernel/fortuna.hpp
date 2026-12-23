// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../../../include/tunix/crypto/sha256.hpp"
#include <stdint.h>
#include <stddef.h>

namespace kernel::crypto {
/// Explicit erasure, including temporary keys and unused keystream.
void wipe(void*, size_t);

using tunix::crypto::Sha256;

/// FreeBSD ChaCha mode uses all four final words as a little-endian counter.
struct Counter {
    uint64_t low = 0, high = 0;

    /// False on exhaustion. The owner checks the whole reservation before use.
    bool add(uint64_t blocks) {
        const auto old = low;
        low += blocks;
        if (low < old && ++high == 0)
            return false;
        return true;
    }
};

/// Resident kernel buffers only; permits key/output aliasing for internal rekey.
void chacha_scalar(const uint8_t key[32], Counter, uint8_t*, size_t);

/// Smallest complete ChaCha20 batches, in bytes. Partial batches use a narrower backend.
inline constexpr size_t avx2_batch = 8 * 64;
inline constexpr size_t avx512_batch = 16 * 64;

/// Separate, resident buffers. Caller qualifies AVX2 and preserves full xstate.
void chacha_avx2(const uint8_t key[32], Counter, uint8_t*, size_t);
/// Same buffer and xstate requirements, with both AVX-512F and AVX2 admitted.
/// A trailing eight-block batch uses AVX2.
void chacha_avx512(const uint8_t key[32], Counter, uint8_t*, size_t);

/** Reserved output is independent of subsequent reseeds. Caller erases after use.
 * Reserve under the owner lock, generate after unlocking. No shared pointers.
 */
struct FortunaOutput {
    uint8_t key[32]{};
    Counter counter{};
};

/** FreeBSD Fortuna adaptation; synchronization and source trust belong to owner.
 * 32 SHA-256 pools, exponential reseed selection, ChaCha20 and per-read rekey.
 * @see random.md
 */
class Fortuna {
public:
    /// Exclusive initialization before publication; never reset a live generator.
    void initialize();
    /// Mix bounded input. This method alone cannot establish trusted readiness.
    void event(unsigned pool, uint64_t timestamp, const void*, size_t);
    /// Caller serializes; requires source admission and the pool/time thresholds.
    bool reseed(uint64_t now_ns, bool trusted_seed_ready);
    /// 1..4096 bytes; reserves counters and rekeys before releasing owner lock.
    bool reserve(size_t bytes, FortunaOutput&);

    bool ready() const {
        return seeded_;
    }

private:
    Sha256 pools_[32]{};
    uint64_t lengths_[32]{};
    uint64_t reseeds_ = 0, last_reseed_ = 0;
    uint8_t key_[32]{};
    Counter counter_{};
    bool seeded_ = false;
};
}
