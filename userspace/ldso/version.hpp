// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/loader_object.hpp>

namespace tunix::loader {
/** Version indices are local to each ELF. Resolve them to names before
 * comparing two images. Auxiliary offsets are relative to their own record.
 * Keep only borrowed table addresses in the private symbol index. */
struct Versions {
    struct Definition {
        uint16_t version, flags, index, count;
        uint32_t hash, aux, next;
    };

    struct DefinedName {
        uint32_t name, next;
    };

    struct Need {
        uint16_t version, count;
        uint32_t file, aux, next;
    };

    struct NeededName {
        uint32_t hash;
        uint16_t flags, index;
        uint32_t name, next;
    };

    const uint16_t* indices = nullptr;
    uintptr_t definitions = 0, needs = 0;
    size_t defined = 0, needed = 0;

    static const char* text(const Object& image, size_t offset) {
        for (size_t i = offset; i < image.string_bytes; ++i)
            if (!image.strings[i])
                return i == offset ? nullptr : image.strings + offset;
        return nullptr;
    }

    template <class T> static const T* record(const Object& image, uintptr_t address) {
        if (address % alignof(T) || !range(image, address, sizeof(T)))
            return nullptr;
        return reinterpret_cast<const T*>(address);
    }

    static bool equal(const char* a, const char* b) {
        if (!a || !b)
            return false;
        while (*a && *a == *b) {
            ++a;
            ++b;
        }
        return *a == *b;
    }

    // Recheck each offset during use. Dynamic metadata can be writable in
    // a running program even after a successful admission check.
    template <class F> bool walk(const Object& image, F visit) const {
        uintptr_t at = definitions;
        for (size_t i = 0; i < defined; ++i) {
            const auto* row = record<Definition>(image, at);
            if (!row || row->version != 1 || !row->count || !row->index ||
                row->aux < sizeof(*row) || (i + 1 < defined && row->next < sizeof(*row)))
                return false;
            auto aux = at + row->aux;
            for (unsigned j = 0; j < row->count; ++j) {
                const auto* item = record<DefinedName>(image, aux);
                if (!item || (j + 1 < row->count && item->next < sizeof(*item)))
                    return false;
                const char* version = text(image, item->name);
                if (!version || (!j && !visit(nullptr, row->index, version, row->flags)))
                    return false;
                aux += item->next;
            }
            at += row->next;
        }
        at = needs;
        for (size_t i = 0; i < needed; ++i) {
            const auto* row = record<Need>(image, at);
            if (!row || row->version != 1 || !row->count || row->aux < sizeof(*row) ||
                (i + 1 < needed && row->next < sizeof(*row)))
                return false;
            const auto* file = text(image, row->file);
            if (!file)
                return false;
            auto aux = at + row->aux;
            for (unsigned j = 0; j < row->count; ++j) {
                const auto* item = record<NeededName>(image, aux);
                if (!item || (j + 1 < row->count && item->next < sizeof(*item)))
                    return false;
                const char* version = text(image, item->name);
                if (!version || !visit(file, item->index & 0x7fff, version, item->flags))
                    return false;
                aux += item->next;
            }
            at += row->next;
        }
        return true;
    }

    bool bind(const Object& image) {
        for (size_t i = 0; i < image.dynamic_count && image.dynamic[i].tag; ++i) {
            const auto d = image.dynamic[i];
            const auto address = image.base + d.value;
            switch (d.tag) {
            case 0x6ffffff0: // DT_VERSYM
                if (indices || address % 2 || !range(image, address, image.symbol_count * 2))
                    return false;
                indices = reinterpret_cast<const uint16_t*>(address);
                break;
            case 0x6ffffffc:
                definitions = address;
                break;
            case 0x6ffffffd:
                defined = d.value;
                break;
            case 0x6ffffffe:
                needs = address;
                break;
            case 0x6fffffff:
                needed = d.value;
                break;
            }
        }
        if (!definitions && !needs && !defined && !needed)
            return true;
        return indices && bool(definitions) == bool(defined) && bool(needs) == bool(needed) &&
               walk(image, [](const char*, unsigned, const char*, unsigned) { return true; });
    }

    bool version(const Object& image, size_t index, const char*& result) const {
        result = nullptr;
        if (!indices || (indices[index] & 0x7fff) < 2)
            return true;
        const unsigned id = indices[index] & 0x7fff;
        return walk(image,
                    [&](const char* file, unsigned number, const char* value, unsigned) {
                        if (id != number || bool(file) == bool(image.symbols[index].section))
                            return true;
                        if (result)
                            return false;
                        result = value;
                        return true;
                    }) &&
               result;
    }

    bool matches(const Object& image, size_t index, const char* requested) const {
        if (!requested)
            return !indices || (indices[index] && !(indices[index] & 0x8000));
        const char* provided;
        return version(image, index, provided) && equal(requested, provided);
    }

    // Even unreferenced version requirements are part of the dependency contract.
    template <class Lookup> bool satisfied(const Object& image, Lookup provider) const {
        if (!needed)
            return true;
        return walk(image, [&](const char* file, unsigned, const char* version, unsigned flags) {
            if (!file || (flags & 2)) // VER_FLG_WEAK
                return true;
            const Object* dependency = provider(file);
            if (!dependency)
                return false;
            Versions other;
            bool present = false;
            return other.bind(*dependency) &&
                   other.walk(*dependency,
                              [&](const char* source, unsigned, const char* item, unsigned) {
                                  present |= !source && equal(version, item);
                                  return true;
                              }) &&
                   present;
        });
    }
};
}
