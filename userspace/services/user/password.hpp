// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>

namespace service::users {
/** Password hashing boundary. Each worker owns its scratch; no process-global
 * crypt() state or shared mutable SIMD buffers. Inputs are never logged.
 * Stored work parameters are admitted before work begins, bounding memory
 * and CPU independently of a record's claimed algorithm/cost.
 * @see [Multi-user architecture](multi-user.md)
 */
class Password {
public:
    static constexpr size_t maximum_phrase = 511;
    static constexpr size_t maximum_hash = 384;
    Password();
    ~Password();
    Password(const Password&) = delete;
    Password& operator=(const Password&) = delete;

    /** Generate a standard $y$ record, using 128 fresh entropy bits. Cost 5 is
     * the default; 1..7 are accepted for bounded tests/explicit policy. */
    int generate(const char* phrase, char (&output)[maximum_hash], unsigned cost = 5);
    /** Return 1 for a match, 0 for rejection, -1/errno for a local failure.
     * Bounded yescrypt, SHA-512 crypt and bcrypt imports are supported.
     * Locked/empty or nonadmitted records reject; callers perform dummy work for
     * absent/locked accounts to avoid exposing existence through hash timing. */
    int verify(const char* phrase, const char* hash);
    static bool admitted(const char* hash);

private:
    void* scratch_ = nullptr; ///< Private libxcrypt crypt_data, wiped on release.
};
}
