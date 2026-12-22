// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/loader_object.hpp>

namespace tunix::loader {
/** Validated deferred resolver work. Storage belongs to the loading transaction.
 * No callback executes while decoding an untrusted relocation record. */
struct IndirectRelocation {
    uintptr_t target = 0;
    uintptr_t resolver = 0;
};

/** Decode a local x86-64 IRELATIVE relocation without executing its resolver.
 * The resolver is an image-relative executable address, not a symbol index.
 * Relocation destinations must be writable non-executable image storage.
 */
inline bool indirect_relative(const Object& object, const Rela& relocation,
                              IndirectRelocation& result, const char*& error) {
    error = nullptr;
    if (relocation.info != 37 || relocation.offset > UINTPTR_MAX - object.base ||
        relocation.addend < 0 || uint64_t(relocation.addend) > UINTPTR_MAX - object.base) {
        error = "indirect relocation encoding";
        return false;
    }
    const auto target = object.base + relocation.offset;
    const auto resolver = object.base + uintptr_t(relocation.addend);
    if (!range(object, target, sizeof(uintptr_t), 6) ||
        range(object, target, sizeof(uintptr_t), 1) || !range(object, resolver, 1, 5) ||
        range(object, resolver, 1, 2)) {
        error = "indirect relocation bounds";
        return false;
    }
    result = {target, resolver};
    return true;
}
}
