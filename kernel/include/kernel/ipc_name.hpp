// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/debug.hpp>
#include <kernel/memory.hpp>
#include <kernel/object_index.hpp>
#include <kernel/user_memory.hpp>
#include <tunix/abi.h>

namespace kernel::ipc {
inline constexpr size_t ipc_name_bytes = TU_NAME_MAX + 2; // Slash and terminator.

/** Copy only within the current page. A valid terminator may precede a hole. */
template <bool leading_slash = true>
inline long read_ipc_name(user::Space& space, uintptr_t address, char (&name)[ipc_name_bytes],
                          size_t prefix_bytes = 0) {
    const size_t limit = ipc_name_bytes - prefix_bytes - (leading_slash ? 0 : 1);
    size_t done = 0;
    while (done < limit) {
        if (address > UINTPTR_MAX - done)
            return -TU_EFAULT;
        const auto at = address + done;
        const size_t page_left = memory::page_size - (at & (memory::page_size - 1));
        const size_t count = page_left < limit - done ? page_left : limit - done;
        if (!user::copy_from(space, name + done, at, count))
            return -TU_EFAULT;
        for (size_t end = done + count; done < end; ++done) {
            if (!name[done])
                return done > unsigned(leading_slash) ? long(done) : -TU_EINVAL;
            if ((name[done] == '/') != (leading_slash && !done))
                return -TU_EINVAL;
        }
    }
    return -TU_ENAMETOOLONG;
}

struct IpcName {
    ObjectNode index;
    IpcName* collision = nullptr;
    const char* text = nullptr;
    size_t length = 0;
    void* owner = nullptr;
};

/** Intrusive namespace index. Callers serialize access and own entry lifetimes.
 * The first entry for a hash anchors its collision chain. Exact bytes decide
 * identity, including where different object kinds share one index. */
class IpcNames {
public:
    using Key = unsigned __int128;

    static Key key(const char* text, size_t length, bool kind = false) {
        uint64_t hash = 14695981039346656037ull;
        for (size_t i = 0; i < length; ++i)
            hash = (hash ^ uint8_t(text[i])) * 1099511628211ull;
        return (Key(hash) << 1) | unsigned(kind);
    }

    void* find(Key key, const char* text, size_t length) const {
        auto* node = index_.find(key);
        for (auto* name = node ? static_cast<IpcName*>(node->object) : nullptr; name;
             name = name->collision) {
            if (name->length != length)
                continue;
            size_t i = 0;
            while (i < length && name->text[i] == text[i])
                ++i;
            if (i == length)
                return name->owner;
        }
        return nullptr;
    }

    void insert(IpcName& name, Key key) {
        if (auto* node = index_.find(key)) {
            auto& first = *static_cast<IpcName*>(node->object);
            name.collision = first.collision;
            first.collision = &name;
        } else if (!index_.insert(name.index, key, &name))
            debug::panic("named-ipc", "duplicate namespace key");
    }

    /// Drain an unpublished or retired namespace without assuming a hash width.
    void* take_first() {
        auto* node = index_.lower_bound(0);
        if (!node)
            return nullptr;
        auto& first = *static_cast<IpcName*>(node->object);
        remove(first, node->key);
        return first.owner;
    }

    void remove(IpcName& name, Key key) {
        auto* node = index_.find(key);
        if (!node)
            debug::panic("named-ipc", "missing namespace key");
        auto& first = *static_cast<IpcName*>(node->object);
        if (&first == &name) {
            auto* next = name.collision;
            if (!index_.remove(name.index) || (next && !index_.insert(next->index, key, next)))
                debug::panic("named-ipc", "namespace index removal failed");
        } else {
            auto** link = &first.collision;
            while (*link && *link != &name)
                link = &(*link)->collision;
            if (!*link)
                debug::panic("named-ipc", "missing collided name");
            *link = name.collision;
        }
        name.collision = nullptr;
    }

private:
    ObjectIndex index_;
};
}
