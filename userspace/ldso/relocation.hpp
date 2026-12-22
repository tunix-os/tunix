// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/loader_object.hpp>
#include "ifunc.hpp"

namespace tunix::loader {
struct Definition {
    uintptr_t value = 0;
    uint64_t tls_id = 0;
    size_t tls_value = 0, tls_offset = 0;
    bool tls = false, static_tls = false, indirect = false;
};

/// Default for callers that cannot run an IFUNC resolver during relocation.
struct RejectIndirect {
    bool operator()(uintptr_t, uintptr_t&, const char*& error) const {
        error = "indirect resolver unavailable";
        return false;
    }
};

/// Apply a RELA table of the given byte length to a private staging image.
/// The caller supplies symbol scope and lifetime through resolve. Run ordinary
/// relocations first, then indirect resolvers after their dependencies are ready.
/// On failure error identifies the rejected operation. Earlier writes remain
/// in the image, so discard it instead of publishing a partially relocated object.
template <class Resolve, class Invoke = RejectIndirect>
bool relocate(Object& object, const Rela* entries, size_t bytes, uint64_t tls_id, bool static_tls,
              Resolve resolve, const char*& error, bool indirect_phase = false, Invoke invoke = {},
              bool* has_indirect = nullptr) {
    error = nullptr;
    if (bytes % sizeof(Rela) || (bytes && !entries)) {
        error = "relocation table";
        return false;
    }
    for (size_t i = 0; i < bytes / sizeof(Rela); ++i) {
        const auto& r = entries[i];
        const unsigned type = uint32_t(r.info), index = r.info >> 32;
        if (!type)
            continue;
        if (r.offset > UINTPTR_MAX - object.base) {
            error = "relocation overflow";
            return false;
        }
        const auto target = object.base + r.offset;
        if (!range(object, target, sizeof(uint64_t), 6)) {
            error = "relocation target";
            return false;
        }
        uint64_t value = 0;
        if (type == 37) {
            IndirectRelocation pending;
            if (!indirect_relative(object, r, pending, error))
                return false;
            if (!indirect_phase) {
                if (has_indirect)
                    *has_indirect = true;
                continue;
            }
            if (!invoke(pending.resolver, value, error))
                return false;
        } else if (type == 8) {
            if (indirect_phase)
                continue;
            if (index) {
                error = "relative symbol";
                return false;
            }
            value = object.base + r.addend;
        } else {
            Definition definition;
            if (!index && (type == 16 || type == 17 || type == 18)) {
                if (!object.tls) {
                    error = "local TLS module";
                    return false;
                }
                definition.tls = true;
                definition.static_tls = static_tls;
                definition.tls_id = tls_id;
                definition.tls_offset = object.tls_offset;
            } else if (!resolve(index, definition, error)) {
                return false;
            }
            if (definition.indirect) {
                if (type != 1 && type != 6 && type != 7) {
                    error = "indirect relocation type";
                    return false;
                }
                if (!indirect_phase) {
                    if (has_indirect)
                        *has_indirect = true;
                    continue;
                }
                if (!invoke(definition.value, definition.value, error))
                    return false;
            } else if (indirect_phase) {
                continue;
            }
            switch (type) {
            case 1:
                value = definition.value + r.addend;
                break;
            case 6:
            case 7:
                value = definition.value;
                break;
            case 16:
                if (!definition.tls) {
                    error = "TLS module definition";
                    return false;
                }
                value = definition.tls_id;
                break;
            case 17:
                if (!definition.tls) {
                    error = "TLS symbol";
                    return false;
                }
                value = definition.tls_value + r.addend;
                break;
            case 18:
                if (!definition.tls || !definition.static_tls) {
                    error = "initial-exec TLS requires startup allocation";
                    return false;
                }
                value = definition.tls_value - definition.tls_offset + r.addend;
                break;
            default:
                error = "unsupported relocation";
                return false;
            }
        }
        // ELF relocation offsets need not have C++ uint64_t alignment.
        __builtin_memcpy(reinterpret_cast<void*>(target), &value, sizeof(value));
    }
    return true;
}

inline const char* name(const Object& object, size_t offset) {
    if (offset >= object.string_bytes)
        return nullptr;
    for (size_t i = offset; i < object.string_bytes; ++i)
        if (!object.strings[i])
            return object.strings + offset;
    return nullptr;
}

inline bool definition(const Object& object, const Symbol& symbol, uint64_t id, bool startup,
                       Definition& out) {
    const auto kind = symbol.info & 15;
    if ((symbol.info >> 4) > 2 || (kind == 10 && symbol.section == 0xfff1))
        return false;
    out = {};
    out.indirect = kind == 10;
    if (kind == 6) {
        if (!object.tls || symbol.value >= object.tls->memory_bytes ||
            symbol.size > object.tls->memory_bytes - symbol.value)
            return false;
        out.tls = true;
        out.static_tls = startup;
        out.tls_id = id;
        out.tls_value = symbol.value;
        out.tls_offset = object.tls_offset;
    } else {
        if (symbol.section != 0xfff1 && symbol.value > UINTPTR_MAX - object.base)
            return false;
        out.value = symbol.section == 0xfff1 ? symbol.value : object.base + symbol.value;
        if (symbol.section != 0xfff1 && !range(object, out.value, symbol.size ? symbol.size : 1,
                                               (kind == 2 || kind == 10) ? 5 : 4))
            return false;
    }
    return true;
}
}
