// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>

namespace kernel::device::virtio::modern_pci {
// Modern-only QEMU provider. Acquisition verifies this layout before the first
// MMIO write. All common-register selectors are serialized by the grant's
// transition mutex; interrupt callbacks touch only ISR/message masking.
inline volatile uint8_t& byte(volatile uint32_t* r, unsigned offset) {
    return reinterpret_cast<volatile uint8_t*>(r)[offset];
}

inline volatile uint16_t& half(volatile uint32_t* r, unsigned offset) {
    return reinterpret_cast<volatile uint16_t*>(r)[offset / 2];
}

inline void address(volatile uint32_t* r, unsigned offset, uint64_t value) {
    r[offset / 4] = uint32_t(value);
    r[offset / 4 + 1] = uint32_t(value >> 32);
}

inline bool quiescent(volatile uint32_t* r) {
    const auto status = byte(r, 20);
    return status != 255 && !(status & (4 | 64 | 128));
}

inline bool readback(volatile uint32_t* r) {
    asm volatile("mfence" ::: "memory");
    const auto value = byte(r, 20);
    asm volatile("mfence" ::: "memory");
    return value != 255;
}

inline bool drain(volatile uint32_t* r) {
    byte(r, 20) = 0;
    const auto deadline = clock::now() + 2000000000;
    do {
        if (!byte(r, 20))
            return true; // Device reset acknowledgement retires DMA.
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}

inline uint64_t offered_features(volatile uint32_t* r) {
    r[0] = 0;
    const uint64_t low = r[1];
    r[0] = 1;
    return low | (uint64_t(r[1]) << 32);
}

inline bool accept_features(volatile uint32_t* r, uint64_t features) {
    byte(r, 20) = 1;
    byte(r, 20) = 3;
    r[2] = 0;
    r[3] = uint32_t(features);
    r[2] = 1;
    r[3] = uint32_t(features >> 32);
    byte(r, 20) = 11;
    return byte(r, 20) == 11;
}

inline void noop(volatile uint32_t*) {}

inline void ack(volatile uint32_t* r) {
    const uint8_t value = byte(r, 0x1000);
    (void)value;
}

inline bool pending(volatile uint32_t* r) {
    return (byte(r, 0x1000) & 3) != 0;
}

} // namespace kernel::device::virtio::modern_pci
