// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "version.hpp"

namespace tunix::loader {
inline uint32_t elf_hash(const char* name) {
    uint32_t h = 0;
    while (*name) {
        h = (h << 4) + static_cast<uint8_t>(*name++);
        const auto high = h & 0xf0000000u;
        h = (h ^ (high >> 24)) & ~high;
    }
    return h;
}

/// One hash pair per query, reused across the entire mixed ELF scope.
struct SymbolHash {
    uint32_t sysv, gnu = 5381;

    explicit SymbolHash(const char* name) : sysv(elf_hash(name)) {
        while (*name)
            gnu = gnu * 33 + static_cast<uint8_t>(*name++);
    }
};

/** Valid only while the owning image is mapped. GNU bloom filters avoid
 * probing most objects. SysV remains supported for existing packages.
 * A malformed chain is an error, distinct from a successful miss. */
struct SymbolTable {
    const uint32_t* buckets = nullptr;
    const uint32_t* chains = nullptr;
    uint32_t count = 0;
    GnuHash gnu;
    Versions versions;

    bool bind(const Object& image) {
        *this = {};
        if (!versions.bind(image))
            return false;
        for (size_t i = 0; i < image.dynamic_count && image.dynamic[i].tag; ++i) {
            const auto& entry = image.dynamic[i];
            if (entry.tag != 4 && entry.tag != 0x6ffffef5)
                continue;
            if (entry.value > UINTPTR_MAX - image.base)
                return false;
            const auto address = image.base + entry.value;
            if (entry.tag == 0x6ffffef5) {
                size_t symbols;
                GnuHash index;
                if (!index.bind(image, address, symbols) || symbols != image.symbol_count)
                    return false;
                gnu = index;
                continue;
            }
            if (address % alignof(uint32_t) || !range(image, address, 8))
                return false;
            const auto* words = reinterpret_cast<const uint32_t*>(address);
            const size_t n = words[0];
            if (!n || words[1] != image.symbol_count ||
                !range(image, address, (2 + n + image.symbol_count) * sizeof(*words)))
                return false;
            buckets = words + 2;
            chains = buckets + n;
            count = uint32_t(n);
        }
        return count || gnu.count;
    }

    bool find(const Object& image, const char* text, const SymbolHash& hash, const Symbol*& result,
              const char* version = nullptr) const {
        result = nullptr;
        auto candidate = [&](size_t index) {
            const auto& symbol = image.symbols[index];
            if (!symbol.section || !(symbol.info >> 4) || (symbol.other & 3) == 1 ||
                (symbol.other & 3) == 2)
                return true;
            size_t cursor = symbol.name;
            const char* input = text;
            while (cursor < image.string_bytes && image.strings[cursor] == *input) {
                if (!*input) {
                    if (versions.matches(image, index, version))
                        result = &symbol;
                    return true;
                }
                ++cursor;
                ++input;
            }
            return cursor < image.string_bytes;
        };
        if (gnu.count) {
            const auto h = hash.gnu;
            const uint64_t bits = (1ull << (h & 63)) | (1ull << ((h >> gnu.shift) & 63));
            if ((gnu.bloom[(h >> 6) & gnu.mask] & bits) != bits)
                return true;
            size_t i = gnu.buckets[h % gnu.count];
            if (!i)
                return true;
            if (i < gnu.first)
                return false;
            for (; i < image.symbol_count; ++i) {
                const auto word = gnu.chains[i - gnu.first];
                if ((word | 1) == (h | 1) && !candidate(i))
                    return false;
                if (result || (word & 1))
                    return true;
            }
            return false;
        }
        if (!count)
            return false;
        auto index = buckets[hash.sysv % count];
        for (size_t visited = 0; index; ++visited, index = chains[index]) {
            if (index >= image.symbol_count || visited >= image.symbol_count || !candidate(index))
                return false;
            if (result)
                break;
        }
        return true;
    }
};
}
