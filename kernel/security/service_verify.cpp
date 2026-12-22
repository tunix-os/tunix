// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/service_image.hpp>
#include <monocypher-ed25519.h>

namespace kernel::service_image {
namespace {
constexpr uint8_t domain[16] = {'T', 'U', 'N', 'I', 'X', '-', 'S', 'E',
                                'R', 'V', 'I', 'C', 'E', 0,   0,   0};

uint64_t little(const uint8_t* p, unsigned bytes) {
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) {
        value |= uint64_t(p[i]) << (8 * i);
    }
    return value;
}

bool same(const uint8_t* a, const uint8_t* b, size_t bytes) {
    uint8_t difference = 0;
    for (size_t i = 0; i < bytes; ++i) {
        difference |= a[i] ^ b[i];
    }
    return difference == 0;
}
}

Error verify(const uint8_t* image, size_t bytes, const uint8_t* record, size_t length,
             const uint8_t* trust, size_t trust_bytes, Role expected) {
    if (!image || !bytes || !record || length != record_size || !trust ||
        trust_bytes != trust_size) {
        return Error::bounds;
    }
    if (!same(record, domain, sizeof(domain)) || little(record + 16, 4) != 1 ||
        little(record + 20, 4) != payload_size || little(record + 24, 4) != 1 ||
        little(record + 40, 8) != bytes) {
        return Error::format;
    }
    for (size_t i = 144; i < payload_size; ++i) {
        if (record[i]) {
            return Error::format;
        }
    }
    if (!uint32_t(expected) || uint32_t(expected) > role_count ||
        little(record + 28, 4) != uint32_t(expected)) {
        return Error::role;
    }
    if (little(record + 32, 4) != image_abi || little(record + 36, 4) != policy_abi) {
        return Error::abi;
    }
    if (!same(record + 48, trust + 32, 32)) {
        return Error::build;
    }
    // Pure Ed25519 signs the complete domain-separated record, including the
    // ELF digest. This is neither Ed25519ph nor Monocypher's BLAKE2b EdDSA.
    if (crypto_ed25519_check(record + payload_size, trust, record, payload_size)) {
        return Error::signature;
    }
    uint8_t digest[64];
    crypto_sha512(digest, image, bytes);
    return same(digest, record + 80, sizeof(digest)) ? Error::none : Error::digest;
}
}
