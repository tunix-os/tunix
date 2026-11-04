#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::crypto {
/// Explicit erasure, including temporary keys and unused keystream.
void wipe(void*, size_t);

/** Allocation-free incremental SHA-256. init before update; finish erases state. */
struct Sha256 {
    uint32_t state[8]{};
    uint64_t bytes = 0;
    uint8_t buffer[64]{};
    void init();
    void update(const void*, size_t);
    void finish(uint8_t output[32]);
};

/// FreeBSD ChaCha mode uses all four final words as a little-endian counter.
struct Counter {
    uint64_t low = 0, high = 0;
    bool add(uint64_t blocks); // False on exhaustion; never reuse a counter.
};

using Stream = void (*)(const uint8_t*, Counter, uint8_t*, size_t);
/// Resident kernel buffers only; permits key/output aliasing for internal rekey.
void chacha_scalar(const uint8_t key[32], Counter, uint8_t*, size_t);
/// Explicit SIMD: caller owns extended-state preservation and CPU qualification.
void chacha_avx2(const uint8_t key[32], Counter, uint8_t*, size_t);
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
