// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/memory.hpp>
#include <new>
#include <kernel/object_index.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs_topology.hpp>

namespace kernel::vfs {
struct NoInsertionHint {};

/** Mount-local canonical names. Item embeds Dentry first and owns an index
 * node. Namespace traversal still checks search permission and mount covers.
 * FAT short names and alternate spellings fall through to the directory decoder.
 */
template <class Item, class Hint = NoInsertionHint> class NameCache {
    struct Miss {
        ObjectNode index;
        Miss* next = nullptr;
        char name[256]{};
        uint64_t epoch = 0;
        [[no_unique_address]] Hint hint{};
    };

    struct Shard {
        SpinLock lock;
        ObjectIndex positive;
        ObjectIndex negative;
        Miss *oldest = nullptr, *newest = nullptr;
        thread::Mutex fill;
        bool closed = false;
    };

    Shard shards[64];
    SpinLock epoch_lock;
    uint64_t next_epoch = 1;

    // Caller holds directory lifecycle admission against edits. Independent
    // cold fills may need to establish the same parent's epoch concurrently.
    uint64_t directory_epoch(Dentry& parent) {
        auto epoch = __atomic_load_n(&parent.name_epoch, __ATOMIC_ACQUIRE);
        if (epoch)
            return epoch;
        LockedIrq lock(epoch_lock);
        epoch = __atomic_load_n(&parent.name_epoch, __ATOMIC_RELAXED);
        if (!epoch && next_epoch) {
            epoch = next_epoch++;
            __atomic_store_n(&parent.name_epoch, epoch, __ATOMIC_RELEASE);
        }
        return epoch;
    }

    static bool equal(const char* a, const char* b) {
        while (*a && *a == *b) {
            ++a;
            ++b;
        }
        return *a == *b;
    }

    static unsigned __int128 key(Dentry& parent, const char* name) {
        uint64_t hash = uintptr_t(&parent) >> 5;
        while (*name)
            hash = (hash ^ uint8_t(*name++)) * UINT64_C(1099511628211);
        return (static_cast<unsigned __int128>(uintptr_t(&parent)) << 64) | hash;
    }

    static Item& item(Dentry& entry) {
        static_assert(offsetof(Item, entry) == 0);
        return reinterpret_cast<Item&>(entry);
    }

    static Dentry* first(Shard& shard, unsigned __int128 k) {
        auto* n = shard.positive.find(k);
        return n ? static_cast<Dentry*>(n->object) : nullptr;
    }

    static Dentry* find_locked(Shard& shard, unsigned __int128 k, const char* name) {
        for (auto* d = first(shard, k); d; d = d->hash_next)
            if (equal(d->name, name))
                return d;
        return nullptr;
    }

    // A negative hit is exact even on hash collision and pointer reuse.
    // The non-repeating parent epoch is withdrawn on every membership edit.
    static const Miss* absent(Shard& shard, unsigned __int128 k, Dentry& parent, const char* name) {
        const auto epoch = __atomic_load_n(&parent.name_epoch, __ATOMIC_ACQUIRE);
        const auto* entry = epoch ? shard.negative.find(k) : nullptr;
        const auto* miss = entry ? static_cast<const Miss*>(entry->object) : nullptr;
        return miss && miss->epoch == epoch && equal(miss->name, name) ? miss : nullptr;
    }

    static Miss* pop_oldest(Shard& shard) {
        auto* miss = shard.oldest;
        if (miss) {
            shard.negative.remove(miss->index);
            shard.oldest = miss->next;
            if (!shard.oldest)
                shard.newest = nullptr;
            miss->next = nullptr;
        }
        return miss;
    }

public:
    ~NameCache() {
        prune_absent(SIZE_MAX);
    }

    /// Pressure passes bound work per shard. Remove membership before returning
    /// storage to the heap, which may sleep.
    void prune_absent(size_t per_shard = 4) {
        for (auto& shard : shards) {
            for (size_t i = 0; i < per_shard; ++i) {
                Miss* miss;
                {
                    LockedIrq lock(shard.lock);
                    miss = pop_oldest(shard);
                }
                if (!miss)
                    break;
                memory::deallocate(miss);
            }
        }
    }

    /** Pin before releasing the shard. Release the caller's previous Path
     * outside it, since final reference destruction can sleep. */
    long lookup(Dentry& parent, const char* name, Path& out) {
        const auto k = key(parent, name);
        auto& shard = shards[uint64_t(k) % 64];
        Dentry* hit;
        {
            LockedIrq lock(shard.lock);
            if (shard.closed)
                return -TU_ENOENT;
            hit = find_locked(shard, k, name);
            if (!hit)
                return absent(shard, k, parent, name) ? -TU_ENOENT : -TU_EAGAIN;
            retain(*hit);
        }
        out = Path::adopt(hit);
        return 0;
    }

    /// The backend index mutex excludes positive membership changes.
    Dentry* find(Dentry& parent, const char* name) {
        const auto k = key(parent, name);
        return find_locked(shards[uint64_t(k) % 64], k, name);
    }

    /** Retrieve a lookup result under exclusive directory admission, held
     * through the subsequent insertion. No pointers into reclaimable storage
     * escape. A missing, retired or superseded entry returns a cold hint. */
    Hint insertion_hint(Dentry& parent, const char* name) {
        const auto k = key(parent, name);
        auto& shard = shards[uint64_t(k) % 64];
        LockedIrq lock(shard.lock);
        const auto* miss = !shard.closed ? absent(shard, k, parent, name) : nullptr;
        return miss ? miss->hint : Hint{};
    }

    void remember_absent(Dentry& parent, const char* name, Hint hint = {}) {
        const auto k = key(parent, name);
        auto& shard = shards[uint64_t(k) % 64];
        unsigned length = 0;
        while (length < sizeof(Miss::name) && name[length])
            ++length;
        if (length == sizeof(Miss::name))
            return;
        // Allocate on demand; the ceiling grows with managed RAM. A failed
        // reservation only costs another directory scan on a later lookup.
        const auto ceiling = 16 + memory::pages.managed_pages() / (64 * 128);
        const auto epoch = directory_epoch(parent);
        if (!epoch)
            return;
        auto* storage = memory::allocate(sizeof(Miss), alignof(Miss));
        if (!storage)
            return;
        auto* fresh = new (storage) Miss{};
        __builtin_memcpy(fresh->name, name, length + 1);
        {
            LockedIrq lock(shard.lock);
            if (!shard.closed) {
                if (auto* entry = shard.negative.find(k)) {
                    auto* miss = static_cast<Miss*>(entry->object);
                    __builtin_memcpy(miss->name, name, length + 1);
                    miss->epoch = epoch;
                    miss->hint = hint;
                } else {
                    auto* retired = shard.negative.count() >= ceiling ? pop_oldest(shard) : nullptr;
                    fresh->epoch = epoch;
                    fresh->hint = hint;
                    shard.negative.insert(fresh->index, k, fresh);
                    if (shard.newest)
                        shard.newest->next = fresh;
                    else
                        shard.oldest = fresh;
                    shard.newest = fresh;
                    fresh = retired;
                }
            }
        }
        memory::deallocate(fresh);
    }

    thread::Mutex& fill_gate(Dentry& parent, const char* name) {
        return shards[uint64_t(key(parent, name)) % 64].fill;
    }

    void insert(Dentry& entry, bool directory_changed = true) {
        const auto k = key(*entry.parent, entry.name);
        auto& shard = shards[uint64_t(k) % 64];
        LockedIrq lock(shard.lock);
        if (directory_changed)
            __atomic_store_n(&entry.parent->name_epoch, uint64_t(0), __ATOMIC_RELEASE);
        if (auto* head = first(shard, k)) {
            entry.hash_next = head->hash_next;
            head->hash_next = &entry;
        } else if (!shard.positive.insert(item(entry).index, k, &entry)) {
            debug::panic("VFS", "duplicate name key");
        }
    }

    // Pruning decides and unpublishes under the same shard used by lookup
    // to acquire its pin. A retained path must keep canonical name identity.
    bool remove(Dentry& entry, bool cache_only = false) {
        const auto k = key(*entry.parent, entry.name);
        auto& shard = shards[uint64_t(k) % 64];
        LockedIrq lock(shard.lock);
        if (cache_only &&
            (__atomic_load_n(&entry.references, __ATOMIC_ACQUIRE) != 1 || mountpoint(entry)))
            return false;
        if (!cache_only)
            __atomic_store_n(&entry.parent->name_epoch, uint64_t(0), __ATOMIC_RELEASE);
        auto* head = first(shard, k);
        if (!head)
            debug::panic("VFS", "missing name key");
        if (head == &entry) {
            auto* next = entry.hash_next;
            if (!shard.positive.remove(item(entry).index) ||
                (next && !shard.positive.insert(item(*next).index, k, next)))
                debug::panic("VFS", "lost name index membership");
        } else {
            auto** link = &head->hash_next;
            while (*link && *link != &entry)
                link = &(*link)->hash_next;
            if (!*link)
                debug::panic("VFS", "lost dentry collision");
            *link = entry.hash_next;
        }
        entry.hash_next = nullptr;
        return true;
    }

    /// Teardown fences all readers before cache-owned pins are released.
    void close() {
        for (auto& shard : shards) {
            LockedIrq lock(shard.lock);
            shard.closed = true;
        }
    }
};
}
