#pragma once
#include <kernel/file_pages.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/tuning.hpp>

namespace kernel::vfs {
/** Opportunistic mount-local shrinker. Call before taking backend/domain leases.
 * Only cache-owned leaf names and unreferenced clean inodes can be detached.
 * Try-only lifecycle/domain entry avoids inversion with namespace walks. Final
 * reference release happens after every backend lock is dropped. */
template <class State, class Linked>
void prune_metadata(State& state, Linked linked, bool reclaim_inodes = true) {
    if (!state.mutex.lock())
        return;
    const bool needed =
        !state.closing && (state.count >= tuning::get(tuning::inode_cache_entries) ||
                           state.entry_count >= tuning::get(tuning::dentry_cache_entries));
    state.mutex.unlock();
    if (!needed)
        return;

    auto enter = [&]() {
        if (!state.files.gate.try_lock())
            return false;
        if (!state.io.try_lock()) {
            state.files.unlock();
            return false;
        }
        if (!state.mutex.lock()) {
            state.io.unlock();
            state.files.unlock();
            return false;
        }
        return true;
    };
    auto leave = [&]() {
        state.mutex.unlock();
        state.io.unlock();
        state.files.unlock();
    };
    if (!enter())
        return;
    decltype(state.entries) names = nullptr;
    unsigned retired = 0;
    for (auto** at = &state.entries; *at && retired < 64;) {
        auto* item = *at;
        if (__atomic_load_n(&item->entry.references, __ATOMIC_ACQUIRE) != 1 ||
            mountpoint(item->entry)) {
            at = &item->next;
            continue;
        }
        *at = item->next;
        item->next = names;
        names = item;
        --state.entry_count;
        ++retired;
    }
    leave();
    while (names) {
        auto* item = names;
        names = item->next;
        release(&item->entry);
        tuning::reclaimed_metadata();
    }
    if (!reclaim_inodes || !enter())
        return;
    decltype(state.buckets[0] + 0) nodes = nullptr;
    retired = 0;
    for (auto& bucket : state.buckets)
        for (auto** at = &bucket; *at && retired < 64;) {
            auto* item = *at;
            auto& source = item->pages;
            if (__atomic_load_n(&item->node.references, __ATOMIC_ACQUIRE) != 1 || !linked(*item) ||
                source.cache.mappings.count() ||
                __atomic_load_n(&source.cache.failure, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(&source.cache.dirty_pages, __ATOMIC_ACQUIRE)) {
                at = &item->next;
                continue;
            }
            // No external node owner can begin a new read. Close source jobs
            // only after successful coherent retirement; failures keep identity.
            if (source.domain &&
                (source.discard() || cache::invalidate(source.cache, 0, UINT64_MAX / 4096 + 1))) {
                at = &item->next;
                continue;
            }
            source.closed = true;
            *at = item->next;
            item->next = nodes;
            nodes = item;
            --state.count;
            ++retired;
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
