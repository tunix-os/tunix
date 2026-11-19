#pragma once
#include <kernel/debug.hpp>
#include <kernel/object_index.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs_topology.hpp>

namespace kernel::vfs {
/** Mount-local canonical names. Item embeds Dentry first and owns an index
 * node. Namespace traversal still checks search permission and mount covers.
 * FAT short names and alternate spellings fall through to the directory decoder.
 */
template <class Item> class NameCache {
    struct Miss {
        char name[256]{};
        uint64_t epoch = 0;
    };

    struct Shard {
        SpinLock lock;
        ObjectIndex positive;
        Miss misses[4];
        thread::Mutex fill;
        bool closed = false;
    };

    Shard shards[64];
    uint64_t next_epoch = 1; ///< Backend writer mutex serializes negative publication.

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

public:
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
            if (!hit) {
                const auto& miss = shard.misses[(uint64_t(k) >> 6) % 4];
                const auto epoch = __atomic_load_n(&parent.name_epoch, __ATOMIC_ACQUIRE);
                return epoch && miss.epoch == epoch && equal(miss.name, name) ? -TU_ENOENT
                                                                              : -TU_EAGAIN;
            }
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

    void remember_absent(Dentry& parent, const char* name) {
        const auto k = key(parent, name);
        auto& shard = shards[uint64_t(k) % 64];
        LockedIrq lock(shard.lock);
        auto epoch = __atomic_load_n(&parent.name_epoch, __ATOMIC_RELAXED);
        if (!epoch) {
            if (!next_epoch)
                return;
            epoch = next_epoch++;
            __atomic_store_n(&parent.name_epoch, epoch, __ATOMIC_RELEASE);
        }
        auto& miss = shard.misses[(uint64_t(k) >> 6) % 4];
        unsigned i = 0;
        while (i < sizeof(miss.name) - 1 && name[i]) {
            miss.name[i] = name[i];
            ++i;
        }
        miss.name[i] = 0;
        miss.epoch = name[i] ? 0 : epoch;
    }

    thread::Mutex& fill_gate(Dentry& parent, const char* name) {
        return shards[uint64_t(key(parent, name)) % 64].fill;
    }

    void insert(Dentry& entry) {
        const auto k = key(*entry.parent, entry.name);
        auto& shard = shards[uint64_t(k) % 64];
        LockedIrq lock(shard.lock);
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
