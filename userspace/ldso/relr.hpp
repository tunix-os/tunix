// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/loader_object.hpp>

namespace tunix::loader {
/// Apply packed relative relocations once, before RELA, resolvers and RELRO.
/// An even entry starts a run. Each following odd word describes 63 slots.
/// Monotonic targets prevent double adjustment. The table cannot rewrite itself.
inline bool relocate_packed(const Object& image, const char*& reason) {
    uintptr_t address = 0;
    size_t bytes = 0, stride = 0;
    for (size_t i = 0; i < image.dynamic_count && image.dynamic[i].tag; ++i) {
        const auto d = image.dynamic[i];
        if (d.tag == 35)
            bytes = d.value;
        if (d.tag == 36)
            address = image.base + d.value;
        if (d.tag == 37)
            stride = d.value;
    }
    if (!bytes && !address && !stride)
        return true;
    const auto invalid = [&] {
        reason = "packed relocation geometry";
        return false;
    };
    if (!address || stride != 8 || address % 8 || bytes % 8 || !range(image, address, bytes))
        return invalid();
    uintptr_t cursor = 0;
    const auto* table = reinterpret_cast<const uint64_t*>(address);
    auto adjust = [&](uintptr_t target) {
        if (!range(image, target, 8, 6) || (target < address + bytes && target + 8 > address))
            return false;
        auto* slot = reinterpret_cast<uint64_t*>(target);
        *slot += image.base;
        return true;
    };
    for (size_t i = 0; i < bytes / 8; ++i) {
        auto word = table[i];
        if (!(word & 1)) {
            const auto target = image.base + word;
            if (word % 8 || target < cursor || !adjust(target))
                return invalid();
            cursor = target + 8;
            continue;
        }
        if (!cursor || cursor > UINTPTR_MAX - 63 * 8)
            return invalid();
        for (word >>= 1; word; word &= word - 1)
            if (!adjust(cursor + __builtin_ctzll(word) * 8))
                return invalid();
        cursor += 63 * 8;
    }
    return true;
}
}
