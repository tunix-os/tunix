// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/block.hpp>

namespace kernel::nvme {
/**
 * Optional boot-only write restriction, independent of DMA/device ownership.
 * A single trusted bootstrap caller publishes one immutable partition extent.
 * Concurrent request producers see either a closed window or the entire extent.
 * No revoke/reopen API: controller containment remains the lifetime boundary.
 */
class WriteWindow {
public:
    bool open(uint64_t first, uint64_t count, uint64_t total, unsigned sector_bytes) {
        if (__atomic_load_n(&count_, __ATOMIC_ACQUIRE) || !first || !count || first >= total ||
            count >= total - first || !block::supported_sector_bytes(sector_bytes) ||
            first % (4096 / sector_bytes) || count % (4096 / sector_bytes))
            return false;
        first_ = first;
        __atomic_store_n(&count_, count, __ATOMIC_RELEASE);
        return true;
    }

    bool allows(const block::Request& request) const {
        if (request.operation != block::Operation::write)
            return true;
        const auto count = __atomic_load_n(&count_, __ATOMIC_ACQUIRE);
        if (!count || !request.sectors || request.lba < first_)
            return false;
        const auto offset = request.lba - first_;
        return offset < count && request.sectors <= count - offset;
    }

private:
    uint64_t first_ = 0, count_ = 0;
};

/** Match 16 raw on-disk identity bytes against exactly 32 lowercase hex digits. */
inline bool identity_matches(const uint8_t* bytes, const char* hex) {
    const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; ++i) {
        if (!*hex || *hex++ != digits[bytes[i] >> 4] || !*hex || *hex++ != digits[bytes[i] & 15])
            return false;
    }
    return !*hex;
}
}
