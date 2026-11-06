#pragma once
#include <kernel/file_cache.hpp>
#include <kernel/file_layout.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::vfs {
struct Node;
}

namespace kernel::user {
struct Region;
struct Space;
}

namespace kernel::partition {
class WritableView;
class ReadOnlyView;
}

namespace kernel::file_pages {
struct Source;
struct Resident;

/** Per-filesystem coherence boundary. V7 may split this lock; backend callbacks,
 * cache alias publication and VM retirement currently share one explicit order.
 * User copies must run outside it. Mutator reservation precedes this gate. */
struct Domain {
    thread::Mutex gate;
    thread::Mutex* mutations = nullptr;
    partition::WritableView* writer = nullptr;
    const partition::ReadOnlyView* reader = nullptr;
    Source* sources = nullptr;
    Resident* resident = nullptr;
    Resident* oldest = nullptr;
    unsigned pages = 0;
    static constexpr unsigned limit = 1024;
    struct Alias;
    Alias* aliases[1024]{};
    SpinLock alias_lock;
    user::Space* spaces[256]{}; ///< Prepaid reverse-map snapshot, serialized by gate.
    alignas(16) uint8_t staging[4096]{};
    uint8_t admission[4096]{};
    ~Domain();
    cache::Object* backing() const;
    uint64_t base() const;
    uint64_t epoch() const;
    long raw_read(uint64_t, void*, size_t);
    long raw_write(uint64_t, const void*, size_t);
    void lock();
    void unlock();
    void bind(partition::WritableView&, thread::Mutex&);
    void bind(const partition::ReadOnlyView&, thread::Mutex&);
    long sync(); ///< Caller owns gate; drains inode data before physical metadata.
    long reserve(unsigned pages);
    long revoke_writers();
    long trim_one(Source* except = nullptr);
    long route_read(uint64_t offset, void*, size_t);
    long route_write(uint64_t offset, const void*, size_t);
    unsigned owned_mask(uint64_t physical_page);
};

/** Stable inode incarnation, owned by its node. Final node release retires every
 * cache alias before freeing this object. Mappings separately retain an open
 * description and therefore the original mount/permission policy.
 * @see [File-cache contracts](vm-cache.md)
 */
struct Source {
    cache::Object cache{cache::Kind::data, false, this, nullptr, nullptr, nullptr, nullptr};
    Domain* domain = nullptr;
    vfs::Node* node = nullptr;
    Source* next = nullptr;
    Resident* pages = nullptr;
    Resident* index[64]{};
    uint64_t size = 0;
    void* context = nullptr;
    long (*layout)(void*, uint64_t, Layout&) = nullptr;
    long (*admit_write)(void*, uint64_t, const uint8_t*, size_t) = nullptr;
    SpinLock mapping_lock;
    user::Region* mappings = nullptr;
    unsigned mapping_count = 0;
    bool retiring = false;
    bool closed = false;
    void initialize(Domain&, vfs::Node&, void*, uint64_t, long (*)(void*, uint64_t, Layout&),
                    long (*)(void*, uint64_t, const uint8_t*, size_t));
    long acquire(uint64_t page, cache::Lease&);     ///< Domain held; read/fill canonical data.
    long read(uint64_t offset, void*, size_t);      ///< Domain held; clips only at caller's EOF.
    long writable(uint64_t page, cache::FramePin&); ///< Mutation reservation and domain held.
    long discard(); ///< Domain held; shootdown, flush, alias retirement.
    void destroy(); ///< No mappings remain; called before destroying the enclosing inode.
};
}
