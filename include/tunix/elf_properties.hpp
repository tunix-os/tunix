// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace tunix::elf {
// Shared by the kernel and native interpreter. Read fields bytewise: malformed
// ELF files need not align notes or program headers for C++ object accesses.
inline uint64_t little(const uint8_t* data, unsigned bytes) {
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value |= uint64_t(data[i]) << (i * 8);
    return value;
}

template <class Read>
inline bool shadow_stack_property_read(Read read, size_t bytes, uint64_t phoff, unsigned count,
                                       unsigned stride) {
    if (stride != 56 || !count || phoff > bytes || count > (bytes - phoff) / stride)
        return false;
    bool found = false;
    for (unsigned i = 0; i < count; ++i) {
        uint8_t ph[56];
        if (!read(phoff + size_t(i) * stride, ph, sizeof(ph)))
            return false;
        if (little(ph, 4) != 0x6474e553) // PT_GNU_PROPERTY.
            continue;
        if (found)
            return false;
        const auto offset = little(ph + 8, 8), length = little(ph + 32, 8);
        if (offset > bytes || length > bytes - offset || length < 32 || (offset & 7))
            return false;
        uint8_t note[16];
        if (!read(offset, note, sizeof(note)))
            return false;
        const auto descriptors = little(note + 4, 4);
        if (little(note, 4) != 4 || little(note + 8, 4) != 5 ||
            little(note + 12, 4) != 0x00554e47 || descriptors != length - 16)
            return false;
        uint64_t previous = 0;
        for (size_t cursor = 16; cursor < length;) {
            if (length - cursor < 8)
                return false;
            uint8_t property[8];
            if (!read(offset + cursor, property, sizeof(property)))
                return false;
            const auto type = little(property, 4);
            const auto size = little(property + 4, 4);
            if (type <= previous || size > length - cursor - 8)
                return false;
            previous = type;
            if (type == 0xc0000002) { // GNU_PROPERTY_X86_FEATURE_1_AND.
                uint8_t features[4];
                if (size != 4 || !read(offset + cursor + 8, features, 4) ||
                    !(little(features, 4) & 2))
                    return false;
                found = true;
            }
            const auto padded = (size + 7) & ~uint64_t(7);
            if (padded > length - cursor - 8)
                return false;
            cursor += 8 + padded;
        }
        if (!found)
            return false;
    }
    return found;
}

// Memory-backed users (including the interpreter) share exactly the same parser.
inline bool shadow_stack_property(const uint8_t* file, size_t bytes, uint64_t phoff, unsigned count,
                                  unsigned stride) {
    return shadow_stack_property_read(
        [&](uint64_t at, void* out, size_t size) {
            if (at > bytes || size > bytes - at)
                return false;
            auto* destination = static_cast<uint8_t*>(out);
            for (size_t i = 0; i < size; ++i)
                destination[i] = file[at + i];
            return true;
        },
        bytes, phoff, count, stride);
}

}
