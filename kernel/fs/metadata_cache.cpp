// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/metadata_cache.hpp>
#include <kernel/debug.hpp>

namespace kernel::vfs {
namespace {
thread::Mutex registry;
MetadataShrinker* first = nullptr;
MetadataShrinker* last = nullptr;
}

void register_metadata(MetadataShrinker& item, void* context, void (*prune)(void*)) {
    if (!registry.lock())
        debug::panic("VFS", "metadata registration context");
    item.context = context;
    item.prune = prune;
    if (last)
        last->next = &item;
    else
        first = &item;
    last = &item;
    registry.unlock();
}

void unregister_metadata(MetadataShrinker& item) {
    if (!item.prune)
        return;
    if (!registry.lock())
        debug::panic("VFS", "metadata retirement context");
    MetadataShrinker* previous = nullptr;
    for (auto** at = &first; *at; at = &(*at)->next) {
        if (*at == &item) {
            *at = item.next;
            if (last == &item)
                last = previous;
            break;
        }
        previous = *at;
    }
    item = {};
    registry.unlock();
}

void reclaim_metadata() {
    // This sleepable registry is used only by setup, teardown and pressure.
    // Mount reset enters with no backend locks; try-only admission inside
    // prune avoids blocking other mounts behind a busy filesystem.
    if (!registry.try_lock())
        return;
    if (auto* item = first) {
        if (item != last) {
            first = item->next;
            last->next = item;
            last = item;
            item->next = nullptr;
        }
        item->prune(item->context);
    }
    registry.unlock();
}
}
