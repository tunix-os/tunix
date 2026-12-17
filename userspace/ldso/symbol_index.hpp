#pragma once
#include <tunix/loader_object.hpp>

namespace tunix::loader {
/** SysV ELF hash. Compute once per import, then probe each eligible image. */
inline uint32_t elf_hash(const char* name) {
    uint32_t h = 0;
    while (*name) {
        h = (h << 4) + static_cast<uint8_t>(*name++);
        const auto high = h & 0xf0000000u;
        h = (h ^ (high >> 24)) & ~high;
    }
    return h;
}

/** View of one admitted ELF's DT_HASH, valid only while the image is mapped.
 *
 * Kept outside Object so the interpreter/libc handoff layout stays stable.
 * Search order, visibility scope, IFUNC and provider pins belong to the caller.
 */
struct SymbolTable {
    const uint32_t* buckets = nullptr;
    const uint32_t* chains = nullptr;
    uint32_t count = 0;

    /** Check the whole table extent once. Do not trust bucket or chain contents. */
    bool bind(const Object& image) {
        *this = {}; // A failed rebind must never refer to a retired image.
        for (size_t i = 0; i < image.dynamic_count && image.dynamic[i].tag; ++i) {
            const auto& entry = image.dynamic[i];
            if (entry.tag != 4) // DT_HASH
                continue;
            if (entry.value > UINTPTR_MAX - image.base)
                return false;
            const auto address = image.base + entry.value;
            if (address % alignof(uint32_t) || !range(image, address, 8))
                return false;
            const auto* words = reinterpret_cast<const uint32_t*>(address);
            const size_t n = words[0];
            if (!n || words[1] != image.symbol_count ||
                !range(image, address, (2 + n + image.symbol_count) * sizeof(*words)))
                return false;
            *this = {words + 2, words + 2 + n, uint32_t(n)};
            return true;
        }
        return false;
    }

    /** Return true on a well-formed search, including a miss (null result).
     * Never walk more links than there are symbols, even for a circular chain.
     * The input string is already checked or supplied by the dlsym caller.
     */
    bool find(const Object& image, const char* text, uint32_t hash, const Symbol*& result) const {
        result = nullptr;
        if (!count)
            return false;
        auto index = buckets[hash % count];
        for (size_t visited = 0; index; ++visited, index = chains[index]) {
            if (index >= image.symbol_count || visited >= image.symbol_count)
                return false;
            const auto& symbol = image.symbols[index];
            if (!symbol.section || !(symbol.info >> 4) || (symbol.other & 3))
                continue;
            // Compare while checking bounds. C++ mangled names can be long.
            size_t cursor = symbol.name;
            const char* input = text;
            while (cursor < image.string_bytes && image.strings[cursor] == *input) {
                if (!*input) {
                    result = &symbol;
                    return true;
                }
                ++cursor;
                ++input;
            }
            if (cursor >= image.string_bytes)
                return false;
        }
        return true;
    }
};
}
