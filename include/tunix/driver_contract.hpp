// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <tunix/elf_properties.hpp>

namespace tunix::driver {
// Walk PT_NOTE directly. A stripped driver may have no section table. Require
// one unambiguous Tunix record and keep every read inside the supplied image.
inline bool matches_contract(const uint8_t* elf, size_t bytes, const char* expected, size_t size) {
    using tunix::elf::little;
    const auto equal = [](const uint8_t* p, const char* text, size_t n) {
        for (size_t i = 0; i < n; ++i)
            if (p[i] != uint8_t(text[i]))
                return false;
        return true;
    };
    if (bytes < 64 || !equal(elf, "\177ELF\2\1\1", 7) ||
        little(elf + 18, 2) != 62 || little(elf + 54, 2) != 56)
        return false;
    const uint64_t phoff = little(elf + 32, 8), count = little(elf + 56, 2);
    if (phoff > bytes || count > (bytes - phoff) / 56)
        return false;
    bool found = false;
    for (size_t i = 0; i < count; ++i) {
        const auto* ph = elf + phoff + i * 56;
        if (little(ph, 4) != 4) // PT_NOTE
            continue;
        size_t at = little(ph + 8, 8), length = little(ph + 32, 8);
        if (at > bytes || length > bytes - at)
            return false;
        const size_t end = at + length;
        while (at < end) {
            if (end - at < 12)
                return false;
            const size_t namesz = little(elf + at, 4), descsz = little(elf + at + 4, 4);
            const auto type = little(elf + at + 8, 4);
            at += 12;
            const size_t namespan = (namesz + 3) & ~size_t(3);
            const size_t descspan = (descsz + 3) & ~size_t(3);
            if (namespan > end - at || descspan > end - at - namespan)
                return false;
            if (type == 1 && namesz == 6 && equal(elf + at, "TUNIX", 6)) {
                if (found || descsz != size || !equal(elf + at + namespan, expected, size))
                    return false;
                found = true;
            }
            at += namespan + descspan;
        }
    }
    return found;
}
}
