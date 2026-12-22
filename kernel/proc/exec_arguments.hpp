// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/heap.hpp>
#include <kernel/user_memory.hpp>
#include <tunix/abi.h>
#include <tunix/exec_limits.h>

namespace kernel::user {
/// Size in bytes including the terminator, for an already copied string.
inline size_t string_bytes(const char* text) {
    const char* end = text;
    while (*end)
        ++end;
    return size_t(end - text) + 1;
}

/// Own the strings until the replacement image has its SysV stack.
/// No pointers into the old address space survive exec.
struct Arguments {
    explicit Arguments(size_t budget = TU_ARG_MAX) : limit(budget) {}

    Arguments(const Arguments&) = delete;
    Arguments& operator=(const Arguments&) = delete;

    // Contiguous NUL-terminated strings, argv first. Pointer slots count against
    // the same budget, so even an all-empty vector has bounded copy cost.
    char local[256];
    char* data = local;
    const size_t limit;
    size_t capacity = sizeof(local), used = 0;
    unsigned argc = 0, envc = 0;

    ~Arguments() {
        if (data != local)
            memory::deallocate(data);
    }

    /// Check the combined byte and pointer budget before growing storage.
    /// Returns -TU_E2BIG for excess input or -TU_ENOMEM on allocation failure.
    /// Successful growth invalidates pointers into data. Keep offsets instead.
    long reserve(size_t end, size_t entries) {
        if (end > limit || entries > (limit - end) / sizeof(uintptr_t))
            return -TU_E2BIG;
        if (end <= capacity)
            return 0;
        auto next = capacity * 2;
        while (next < end)
            next *= 2;
        if (next > limit)
            next = limit;
        auto* buffer = static_cast<char*>(memory::allocate(next));
        if (!buffer)
            return -TU_ENOMEM;
        __builtin_memcpy(buffer, data, used);
        if (data != local)
            memory::deallocate(data);
        data = buffer;
        capacity = next;
        return 0;
    }

    long append_kernel(const char* word) {
        const auto size = string_bytes(word);
        if (size > TU_ARG_STR_MAX)
            return -TU_E2BIG;
        if (auto error = reserve(used + size, size_t(argc) + 1))
            return error;
        __builtin_memcpy(data + used, word, size);
        used += size;
        ++argc;
        return 0;
    }

    long environment(const char* key, const char* value) {
        const auto prefix = string_bytes(key) - 1, size = string_bytes(value);
        if (prefix + size > TU_ARG_STR_MAX)
            return -TU_E2BIG;
        if (auto error = reserve(used + prefix + size, size_t(argc) + envc + 1))
            return error;
        __builtin_memcpy(data + used, key, prefix);
        __builtin_memcpy(data + used + prefix, value, size);
        used += prefix + size;
        ++envc;
        return 0;
    }

    long append_user(Space& space, uintptr_t address) {
        const size_t entries = argc + envc + 1;
        const size_t slots = entries * sizeof(uintptr_t);
        if (slots >= limit - used)
            return -TU_E2BIG;
        const size_t room = limit - used - slots;
        size_t left = room < TU_ARG_STR_MAX ? room : TU_ARG_STR_MAX;
        const size_t start = used;
        while (left) {
            // Read within a single user page. Do not require a mapping beyond NUL.
            size_t part = 4096 - (address & 4095);
            // Short strings dominate argv; longer strings amortize the user
            // copy across a page. Grow only after exhausting the current buffer.
            if (used == start && part > 64)
                part = 64;
            if (used < capacity && part > capacity - used)
                part = capacity - used;
            if (part > left)
                part = left;
            if (auto error = reserve(used + part, entries))
                return error;
            if (!copy_from(space, data + used, address, part))
                return -TU_EFAULT;
            for (size_t i = 0; i < part; ++i)
                if (!data[used++])
                    return 0;
            address += part;
            left -= part;
        }
        return -TU_E2BIG;
    }

    // Replace argv[0] with interpreter, optional argument and script pathname.
    // The untouched argument tail and all environment strings move together.
    long script(const char* interpreter, const char* option, const char* path) {
        const size_t discard = argc ? string_bytes(data) : 0;
        const size_t prefix =
            string_bytes(interpreter) + string_bytes(path) + (option ? string_bytes(option) : 0);
        const auto count = argc - (argc != 0) + 2 + (option != nullptr);
        if (auto error = reserve(used - discard + prefix, count + envc))
            return error;
        __builtin_memmove(data + prefix, data + discard, used - discard);
        used = used - discard + prefix;
        argc = count;
        char* out = data;
        const char* words[]{interpreter, option, path};
        for (auto* word : words)
            if (word) {
                const size_t length = string_bytes(word);
                __builtin_memcpy(out, word, length);
                out += length;
            }
        return 0;
    }
};

inline long arguments(Space& space, uintptr_t argv, uintptr_t envp, Arguments& result) {
    for (unsigned kind = 0; kind < 2; ++kind) {
        auto vector = kind ? envp : argv;
        for (; vector; vector += sizeof(uintptr_t)) {
            uintptr_t address;
            if (!copy_from(space, &address, vector, sizeof(address)))
                return -TU_EFAULT;
            if (!address)
                break;
            if (auto error = result.append_user(space, address))
                return error;
            if (kind)
                ++result.envc;
            else
                ++result.argc;
        }
        // Preserve separation from envp even for callers passing an empty argv.
        if (!kind && !result.argc)
            if (auto error = result.append_kernel(""))
                return error;
    }
    return 0;
}

}
