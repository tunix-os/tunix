// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/loader_object.hpp>

namespace tunix::loader {
struct Callbacks {
    uintptr_t single = 0;
    const uintptr_t* array = nullptr;
    size_t count = 0;
};

inline bool callbacks(const Object& object, bool finish, Callbacks& out) {
    Callbacks result;
    size_t bytes = 0;
    for (size_t i = 0; i < object.dynamic_count && object.dynamic[i].tag; ++i) {
        const auto& d = object.dynamic[i];
        if (d.tag == (finish ? 13 : 12)) {
            if (d.value > UINTPTR_MAX - object.base)
                return false;
            result.single = object.base + d.value;
        }
        if (d.tag == (finish ? 26 : 25)) {
            if (d.value > UINTPTR_MAX - object.base)
                return false;
            result.array = reinterpret_cast<const uintptr_t*>(object.base + d.value);
        }
        if (d.tag == (finish ? 28 : 27))
            bytes = d.value;
    }
    if ((result.single && !range(object, result.single, 1, 5)) || bytes % sizeof(uintptr_t) ||
        (bytes && (uintptr_t(result.array) % alignof(uintptr_t) ||
                   !range(object, uintptr_t(result.array), bytes))))
        return false;
    result.count = bytes / sizeof(uintptr_t);
    for (size_t i = 0; i < result.count; ++i)
        if (!range(object, result.array[i], 1, 5))
            return false;
    out = result;
    return true;
}

// Call only after validating the whole graph and releasing registry locks.
inline void invoke(const Callbacks& calls, bool finish) {
    if (!finish && calls.single)
        reinterpret_cast<void (*)()>(calls.single)();
    for (size_t i = 0; i < calls.count; ++i)
        reinterpret_cast<void (*)()>(calls.array[finish ? calls.count - i - 1 : i])();
    if (finish && calls.single)
        reinterpret_cast<void (*)()>(calls.single)();
}
}
