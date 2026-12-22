// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/file_pages.hpp>
#include <kernel/memory.hpp>
#include <kernel/debug.hpp>
#include <kernel/vfs_topology.hpp>
#include <kernel/tuning.hpp>

namespace kernel::vfs {
/** Registered only while the filesystem wrapper owns its mount reference.
 * reset() withdraws the callback before dropping cache pins. */
struct MetadataShrinker {
    MetadataShrinker* next = nullptr;
    void* context = nullptr;
    void (*prune)(void*) = nullptr;
    unsigned pressure_misses = 0; ///< Pace local pressure scans across allocating threads.
};

void register_metadata(MetadataShrinker&, void*, void (*)(void*));
void unregister_metadata(MetadataShrinker&);
void reclaim_metadata();

/** The list orders names by admission. Pinned candidates rotate to the
 * front so the next pressure pass resumes at a different leaf. */
template <class State, class Item> void link_name(State& s, Item& item) {
    item.previous = nullptr;
    item.next = s.entries;
    if (s.entries)
        s.entries->previous = &item;
    else
        s.oldest_name = &item;
    s.entries = &item;
}

template <class State, class Item> void unlink_name(State& s, Item& item) {
    if (item.previous)
        item.previous->next = item.next;
    else
        s.entries = item.next;
    if (item.next)
        item.next->previous = item.previous;
    else
        s.oldest_name = item.previous;
}

/** Backend-mutex-protected inode membership. The tree serves identity lookups;
 * the intrusive list supplies linear teardown and a fair, bounded shrink walk. */
template <class Item> class InodeCache {
    ObjectIndex index;
    Item* first = nullptr;
    Item* cursor = nullptr;

public:
    Item* find(uint64_t key) const {
        auto* n = index.find(key);
        return n ? static_cast<Item*>(n->object) : nullptr;
    }

    void insert(Item& item, uint64_t key) {
        if (!index.insert(item.index, key, &item))
            debug::panic("VFS", "duplicate inode cache key");
        item.next = first;
        item.previous_link = &first;
        if (first)
            first->previous_link = &item.next;
        first = &item;
    }

    void remove(Item& item) {
        if (!index.remove(item.index))
            debug::panic("VFS", "missing inode cache key");
        if (cursor == &item)
            cursor = item.next;
        *item.previous_link = item.next;
        if (item.next)
            item.next->previous_link = item.previous_link;
        item.previous_link = nullptr;
        item.next = nullptr;
    }

    Item* next_candidate() {
        auto* item = cursor ? cursor : first;
        if (item)
            cursor = item->next;
        return item;
    }

    size_t count() const {
        return index.count();
    }

    Item* head() const {
        return first;
    }

    /// Close admission first. Cache pins transfer to the returned list.
    Item* drain() {
        auto* chain = first;
        first = cursor = nullptr;
        index = {};
        return chain;
    }
};

/** Count known cache-owned references in linear time during unmount admission.
 * The caller holds the backend index mutex, so temporary counts need neither
 * allocation nor maintenance on the normal path. Orphan/external pins remain
 * visible as excess references. */
template <class State> bool cache_idle(State& s, bool check_paths = false, unsigned bindings = 0) {
    if (__atomic_load_n(&s.mount.references, __ATOMIC_ACQUIRE) != s.inodes.count() + 1)
        return false;
    auto* root = reinterpret_cast<decltype(s.entries)>(s.mount.root);
    root->cache_owners = 1 + bindings;
    for (auto* d = s.entries; d; d = d->next)
        d->cache_owners = 1;
    for (auto* n = s.inodes.head(); n; n = n->next)
        n->cache_owners = 1 + unsigned(root->entry.node == &n->node);
    for (auto* d = s.entries; d; d = d->next) {
        ++reinterpret_cast<decltype(s.entries)>(d->entry.parent)->cache_owners;
        ++reinterpret_cast<decltype(s.inodes.head())>(d->entry.node)->cache_owners;
    }
    if (check_paths) {
        auto held = [](const auto& d) {
            return mountpoint(d.entry) ||
                   __atomic_load_n(&d.entry.references, __ATOMIC_ACQUIRE) != d.cache_owners;
        };
        if (held(*root))
            return false;
        for (auto* d = s.entries; d; d = d->next)
            if (held(*d))
                return false;
    }
    for (auto* n = s.inodes.head(); n; n = n->next)
        if (__atomic_load_n(&n->node.references, __ATOMIC_ACQUIRE) != n->cache_owners)
            return false;
    return true;
}

/** Opportunistic mount-local shrinker. Call before taking backend/domain leases.
 * Only cache-owned leaf names and unreferenced clean inodes can be detached.
 * Try-only lifecycle/domain entry avoids inversion with namespace walks. Final
 * reference release happens after every backend lock is dropped. */
template <class State, class Linked>
void prune_metadata(State& state, Linked linked, bool pressure = false) {
    // A burst of create/lookup misses can consume the VM's reserve
    // before the next pager tick. As in Linux slab reclaim, let the
    // allocating threads pay for bounded local shrink work. Two scans per
    // batch of misses leave room for busy or referenced objects. This is
    // a rate, never a ceiling on names or open files.
    constexpr unsigned scan_batch = 64;
    if (pressure) {
        state.names.prune_absent();
    } else if (memory::pages.free_pages() < tuning::get(tuning::cache_free_pages)) {
        const auto misses =
            __atomic_fetch_add(&state.shrinker.pressure_misses, 1u, __ATOMIC_RELAXED);
        if (misses % (scan_batch / 2))
            return;
        // Preserve the creator's negative lookup and insertion hint.
    } else {
        const auto inodes = tuning::get(tuning::inode_cache_entries);
        const auto names = tuning::get(tuning::dentry_cache_entries);
        if (!inodes && !names)
            return;
        if (!state.mutex.lock())
            return;
        const bool needed =
            (inodes && state.inodes.count() >= inodes) || (names && state.entry_count >= names);
        state.mutex.unlock();
        if (!needed)
            return;
    }

    auto enter = [&]() {
        if (!state.files.gate.try_lock())
            return false;
        if (!state.io.try_lock()) {
            state.files.unlock();
            return false;
        }
        if (!state.mutex.try_lock()) {
            state.io.unlock();
            state.files.unlock();
            return false;
        }
        if (!state.closing)
            return true;
        state.mutex.unlock();
        state.io.unlock();
        state.files.unlock();
        return false;
    };
    auto leave = [&]() {
        state.mutex.unlock();
        state.io.unlock();
        state.files.unlock();
    };
    if (!enter())
        return;
    decltype(state.entries) names = nullptr;
    const unsigned scan = state.entry_count < scan_batch ? state.entry_count : scan_batch;
    for (unsigned i = 0; i < scan; ++i) {
        auto* item = state.oldest_name;
        unlink_name(state, *item);
        if (!state.names.remove(item->entry, true)) {
            link_name(state, *item);
            continue;
        }
        item->next = names;
        names = item;
        --state.entry_count;
    }
    leave();
    while (names) {
        auto* item = names;
        names = item->next;
        release(&item->entry);
        tuning::reclaimed_metadata();
    }
    if (!enter())
        return;
    decltype(state.inodes.head()) nodes = nullptr;
    const auto candidates = state.inodes.count() < scan_batch ? state.inodes.count() : scan_batch;
    for (size_t i = 0; i < candidates; ++i) {
        auto* item = state.inodes.next_candidate();
        auto& source = item->pages;
        // A mark pins cache identity, never an open reference. Test references
        // first: the installer publishes interest before dropping its Path.
        if (__atomic_load_n(&item->node.references, __ATOMIC_ACQUIRE) != 1 ||
            __atomic_load_n(&item->node.notify_mask, __ATOMIC_ACQUIRE) || !linked(*item) ||
            source.pages || source.pending_io() || source.cache.mappings.count() ||
            __atomic_load_n(&source.cache.failure, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&source.cache.dirty_pages, __ATOMIC_ACQUIRE))
            continue;
        if (source.domain &&
            (source.discard() || cache::invalidate(source.cache, 0, UINT64_MAX / 4096 + 1)))
            continue;
        source.closed = true;
        state.inodes.remove(*item);
        item->next = nodes;
        nodes = item;
    }
    leave();
    while (nodes) {
        auto* item = nodes;
        nodes = item->next;
        release(&item->node);
        tuning::reclaimed_metadata();
    }
}
}
