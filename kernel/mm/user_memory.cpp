// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/vm.h>
#include <tunix/memfd.h>
#include <kernel/cap_profile.hpp>
#include <kernel/storage_profile.hpp>
#include <kernel/owned_pages.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/compression.hpp>
#include <kernel/pager.hpp>
#include <kernel/tuning.hpp>
#include <kernel/console.hpp>
#include <tunix/image_layout.hpp>
#include <tunix/linux_elf.hpp>
#include <tunix/elf_properties.hpp>
#include <kernel/clock.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/vfs.hpp>
#include <kernel/buffered_io.hpp>
#include <kernel/vfs_mutation.hpp>
#include <kernel/thread.hpp>
#include <kernel/preempt.hpp>
#include <kernel/random.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/user_pmd.hpp>
#include <kernel/folio.hpp>
#include <tunix/abi.h>
#include <tunix/jit.h>
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/x86_features.hpp>
#include <kernel/ram_copy.hpp>
#include <new>
#include <kernel/xstate.hpp>
#include <kernel/futex_wait.hpp>

extern "C" const char linux_vdso_start[];
extern "C" char user_copy_start[], user_copy_instruction[], user_copy_recovery[], user_copy_end[];
extern "C" char user_robust_unlock[], user_robust_cas_done[], user_robust_clear[];
extern "C" char entry_text_start[], entry_text_end[], entry_data_start[], entry_data_end[];

namespace kernel::user {

struct SharedSpace {
    ObjectNode index;
    Space* space;
    SharedObject* object;
    size_t regions;
};

struct SharedCharge {
    ObjectNode node;
    size_t objects = 0;
    size_t pages = 0;
};

namespace {
struct SharedPage {
    ObjectNode node;
    owned::Page* page;
    SharedPage* retired_next;
};
}

struct SharedObject {
    unsigned references = 1;
    workload::Controller* controller = nullptr; ///< Creator funds first touches in any peer.
    SharedCharge* charge;                       ///< A wired reservation pins its real-UID account.
    size_t bytes;
    uint64_t extent_generation = 1; ///< Resize ABA protection for unlocked shared faults.
    bool pageable = false;          ///< Explicitly opted-in POSIX/SysV; transport remains wired.
    bool memfd = false;             ///< Independently seal file growth, truncation and data writes.
    SpinLock seal_lock;
    unsigned seals = 0, writable_leases = 0, mapping_leases = 0, futex_pins = 0;
    uint64_t identity;
    // seal_lock protects membership and reservations. Readers may pin spaces,
    // but must drop this lock before acquiring any space topology lease.
    thread::Mutex resize_mutex;
    thread::WaitQueue resize_queue;
    bool resizing = false;
    FutexKey* keys = nullptr;
    ObjectIndex spaces; ///< One weak membership per mapping address space, keyed by address.
    size_t mapping_records = 0;

    struct alignas(64) Domain {
        thread::Mutex lock;
        ObjectIndex pages; ///< Populated slots only, keyed by the full page index.
        // stat() samples ownership without nesting domain locks under
        // metadata. Publish per shard to avoid a global fault-side counter.
        size_t slots = 0;

        SharedPage* find(size_t index) const {
            auto* node = pages.find(index);
            return node ? static_cast<SharedPage*>(node->object) : nullptr;
        }

        void insert(SharedPage& slot, size_t index, owned::Page& page) {
            slot.page = &page;
            owned::retain(page);
            if (!pages.insert(slot.node, index, &slot))
                debug::panic("shared-vm", "duplicate page slot");
            __atomic_store_n(&slots, pages.count(), __ATOMIC_RELAXED);
        }

        void detach_from(size_t first, SharedPage*& retired) {
            while (auto* node = pages.lower_bound(first)) {
                auto* slot = static_cast<SharedPage*>(node->object);
                pages.remove(*node);
                slot->retired_next = retired;
                retired = slot;
            }
            __atomic_store_n(&slots, pages.count(), __ATOMIC_RELAXED);
        }
    } domains[32];

    Domain& domain(size_t page) {
        return domains[page % (sizeof(domains) / sizeof(*domains))];
    }
};

namespace {
void release_shared_pages(SharedPage* pages) {
    while (pages) {
        auto* next = pages->retired_next;
        owned::release(*pages->page);
        memory::deallocate(pages);
        pages = next;
    }
}
}

// Zero-fill or owned immutable image origin, shared by slices and fork.
// Resident frame ownership is independent and remains in reference-counted PTEs.
struct Backing {
    unsigned references = 1;
    size_t bytes;
    Arena arena = Arena::none; ///< Return unmapped holes to the matching placement cursor.
    bool anonymous = false;    ///< Ordinary private mmap. Excludes ELF, stack and JIT setup.
    vfs::Image image{};
    // Borrowed only by the opener of /proc/self/maps while its immutable
    // catalog is live. Linux workers never share an mm across domains.
    const char* guest_name = nullptr;
    const uint8_t* data = nullptr;
    size_t file_bytes = 0;
    size_t image_offset = 0;
    unsigned image_allowed = 7; ///< Metadata views cannot upgrade their read-only ceiling.
    size_t page_offset = 0;
    SharedObject* shared = nullptr;
    unsigned shared_allowed = 0;
    bool private_copy = false; ///< Reads may alias shared slots. Each writer must break COW.

    bool shared_writes() const {
        return shared && !private_copy;
    }

    bool beyond_eof = false; ///< POSIX shared objects check their current extent at fault time.
    file_pages::Source* file_source = nullptr;
    cache::Object* page_cache = nullptr; ///< Common file/image mapping incarnation.
    vfs::File* file = nullptr;
    bool file_shared = false;
    unsigned file_allowed = 0;
    // Protected by the mapped file's exclusive layout domain. Predict only
    // sequential writes on this mapping, never on an unrelated open file.
    uint64_t write_frontier = UINT64_MAX;
    unsigned write_window = 1;
    Backing* retired_next = nullptr;
    void* device_owner = nullptr;
    uint64_t device_physical = 0;
    const uint64_t* device_frames = nullptr; ///< Grant-owned, immutable through device revocation.
    memory::Cache device_cache = memory::Cache::write_back;
    bool device_ram = false; // Trusted provider declaration; cache type is not RAM evidence.
    bool service_retired = false;
    bool service_buffer = false;        ///< Private payload RAM. Never inherited or transferable.
    bool stream_sink = false;           ///< Stream policy: retirement and fork use per-space sinks.
    uint64_t* service_closed = nullptr; // Prepared owned frames, until close commits.
};

/** A wait's VA residency lease, independent of its original physical-frame pin.
 * The pin index outlives unmap/COW and owns one Space reference per active VA.
 * A reused VA remains conservatively pinned until old subscribers retire. */
struct ResidentPin {
    Space* space;
    ObjectNode index;
    unsigned references = 1;
};

namespace {
void wait_resize(SharedObject&);
constexpr uint64_t present = 1, writable = 2, user = 4, cow = 1ull << 9;
constexpr uint64_t inactive = 1ull << 10; // PROT_NONE retains ownership without a present leaf.
constexpr uint64_t borrowed = 1ull << 11; // Trusted adapter owns backing independently of PTEs.
constexpr uint64_t image_evicted = 1ull << 52; // Nonpresent marker; owns no physical frame.
constexpr uint64_t accessed = 1ull << 5;
// A private FREE leaf is read-only until a CPU or checked store cancels discard.
constexpr uint64_t lazy_free = 1ull << 55;
constexpr uint64_t discarding = 1ull << 56; // Unpublished PFN awaiting its shootdown.
constexpr uint64_t nx = 1ull << 63, address_mask = 0x000ffffffffff000ull;

size_t charged_service_pages;

size_t service_limit(tuning::Key key) {
    const auto configured = tuning::get(key);
    if (configured)
        return configured;
    // A service alias may need one inert physical frame for every mapped page.
    // Use the same proportions as the VM's wired shared-memory budgets.
    return memory::pages.managed_pages() / (key == tuning::service_mapping_system_limit ? 16 : 64);
}

bool service_charge(Space& space, size_t bytes, bool inherited = false) {
    if (!bytes)
        return true;
    const auto pages = bytes / memory::page_size;
    const auto local = space.service_bytes / memory::page_size;
    const auto local_limit = service_limit(tuning::service_mapping_space_limit);
    // A lower limit blocks new enrollment. Fork may inherit the parent's
    // existing address geometry, but must fund its own inert backing.
    if (!inherited && (local > local_limit || pages > local_limit - local))
        return false;
    const auto limit = service_limit(tuning::service_mapping_system_limit);
    auto used = __atomic_load_n(&charged_service_pages, __ATOMIC_RELAXED);
    do {
        if (used > limit || pages > limit - used)
            return false;
    } while (!__atomic_compare_exchange_n(&charged_service_pages, &used, used + pages, true,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    space.service_bytes += bytes;
    return true;
}

void service_uncharge(Space& space, size_t bytes) {
    if (!bytes)
        return;
    const auto pages = bytes / memory::page_size;
    if (bytes > space.service_bytes ||
        __atomic_fetch_sub(&charged_service_pages, pages, __ATOMIC_RELAXED) < pages)
        debug::panic("user-vm", "service mapping charge underflow");
    space.service_bytes -= bytes;
}

uint64_t image_metrics[9]{};
#if TUNIX_SELF_TESTS || TUNIX_EXT2_TEST
size_t metadata_budget = SIZE_MAX; // Diagnostic boot only, before userspace starts.
#endif
#if TUNIX_SELF_TESTS
size_t frame_budget = SIZE_MAX; // Only bootstrap tests mutate this failpoint.
void (*fault_rollback_hook)(owned::Page&, void*) = nullptr;
void* fault_rollback_context = nullptr;
uint64_t resize_space_visits = 0, resize_leaf_removals = 0, resize_shootdowns = 0;
#endif
#if TUNIX_SELF_TESTS || TUNIX_EXT2_TEST
thread::Completion* fault_prepared = nullptr;
thread::Completion* fault_resume = nullptr;
#endif

enum class SpaceWait { resize, publication, lock_policy };

class Guard {
public:
    explicit Guard(Space& space, bool shared = false, bool resize_owner = false,
                   SpaceWait wait = SpaceWait::resize)
        : space_(space), shared_(shared), resize_owner_(resize_owner), wait_(wait) {
        for (;;) {
            if (!(shared_ ? space_.topology.lock_shared(token_) : space_.topology.lock()))
                debug::panic("user-vm", "transaction outside thread context");
            if (!blocked())
                break;
            if (shared_)
                space_.topology.unlock_shared(token_);
            else
                space_.topology.unlock();
            space.resize_queue.wait(
                [](void* pointer) { return !static_cast<Guard*>(pointer)->blocked(); }, this);
        }
    }

    ~Guard() {
        if (shared_)
            space_.topology.unlock_shared(token_);
        else
            space_.topology.unlock();
    }

private:
    bool blocked() const {
        if (!resize_owner_ && __atomic_load_n(&space_.resize_blocks, __ATOMIC_ACQUIRE))
            return true;
        if (wait_ == SpaceWait::publication)
            return __atomic_load_n(&space_.lock_publications, __ATOMIC_ACQUIRE) != 0;
        return wait_ == SpaceWait::lock_policy &&
               __atomic_load_n(&space_.lock_policy_edit, __ATOMIC_ACQUIRE);
    }

    Space& space_;
    bool shared_;
    bool resize_owner_;
    SpaceWait wait_;
    unsigned token_ = 0;
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

// New pageable extents reserve quota under topology and populate through the
// existing fault paths. Fork and destructive mapping edits wait for commit.
class FutureMapping {
public:
    explicit FutureMapping(Space& space) : space_(space) {}

    bool reserve(Region* const* regions, size_t count);

    bool reserve(Region& region) {
        Region* only = &region;
        return reserve(&only, 1);
    }

    long finish(long address);

private:
    Space& space_;
    uintptr_t begin_ = 0, end_ = 0;
};

// A topology lease always precedes a domain. Never hold two domains: adjacent
// copies can cross stripes without deadlock, and fork waits for the whole lease.
class PageGuard {
    thread::Mutex& lock_;

public:
    PageGuard(Space& space, uintptr_t address)
        : lock_(space.domains[(address >> 12) % Space::domain_count].mutex) {
        if (!lock_.lock())
            debug::panic("user-vm", "page access outside thread context");
    }

    ~PageGuard() {
        lock_.unlock();
    }

    PageGuard(const PageGuard&) = delete;
    PageGuard& operator=(const PageGuard&) = delete;
};

void* metadata(size_t bytes, size_t align = 16) {
#if TUNIX_SELF_TESTS || TUNIX_EXT2_TEST
    if (!metadata_budget) {
        return nullptr;
    }
    if (metadata_budget != SIZE_MAX) {
        --metadata_budget;
    }
#endif
    return memory::allocate(bytes, align);
}

void retain_backing(Backing& backing) {
    const auto previous = __atomic_fetch_add(&backing.references, 1u, __ATOMIC_RELAXED);
    if (!previous || previous == UINT32_MAX) {
        debug::panic("user-vm", "invalid backing reference");
    }
}

void release_frame(uint64_t physical);

SpinLock file_retire_lock;
thread::Mutex file_reaper_start;
thread::WaitQueue file_retire_queue;
Backing* file_retired = nullptr;
bool file_reaper_ready = false;

void reap_files(void*) {
    for (;;) {
        Backing* b = nullptr;
        {
            LockedIrq lock(file_retire_lock);
            if (file_retired) {
                b = file_retired;
                file_retired = b->retired_next;
            }
        }
        if (!b) {
            file_retire_queue.wait(
                [](void*) {
                    LockedIrq lock(file_retire_lock);
                    return file_retired != nullptr;
                },
                nullptr);
            continue;
        }
        vfs::put(b->file);
        b->~Backing();
        memory::deallocate(b);
    }
}

bool start_file_reaper() {
    if (!file_reaper_start.lock())
        return false;
    if (!file_reaper_ready)
        file_reaper_ready = thread::create(reap_files, nullptr) != nullptr;
    file_reaper_start.unlock();
    return file_reaper_ready;
}

void release_backing(Backing& backing) {
    if (!__atomic_sub_fetch(&backing.references, 1u, __ATOMIC_ACQ_REL)) {
        if (backing.file) {
            {
                LockedIrq lock(file_retire_lock);
                backing.retired_next = file_retired;
                file_retired = &backing;
            }
            file_retire_queue.wake_all();
            return;
        }
        if (backing.shared) {
            {
                LockedIrq guard(backing.shared->seal_lock);
                --backing.shared->mapping_leases;
                if (!backing.private_copy && (backing.shared_allowed & write))
                    --backing.shared->writable_leases;
            }
            release_shared(*backing.shared);
        }
        if (backing.service_closed) {
            for (size_t i = 0; i < backing.bytes / 4096; ++i)
                release_frame(backing.service_closed[i]);
            memory::deallocate(backing.service_closed);
        }
        backing.~Backing();
        memory::deallocate(&backing);
    }
}

Region* new_region(uintptr_t begin, uintptr_t end, unsigned permissions) {
    auto* storage = metadata(sizeof(Region));
    if (!storage) {
        return nullptr;
    }
    auto* backing = static_cast<Backing*>(metadata(sizeof(Backing)));
    if (!backing) {
        memory::deallocate(storage);
        return nullptr;
    }
    new (backing) Backing{1, end - begin};
    return new (storage) Region{begin, end, 0, permissions, backing};
}

// Reserve a reverse-map slot before publishing any shared topology change.
// The existing backing/transaction pins the object until the region owns it.
bool prepare_mapping(Region& region, SharedObject* object, Space& space, bool* retry = nullptr) {
    if (!object)
        return true;
    SharedSpace* prepared = nullptr;
    for (;;) {
        {
            LockedIrq guard(object->seal_lock);
            // New maps and fork retry across resize. A split already holds the
            // parent region's space membership and may finish under its writer.
            if (retry && object->resizing) {
                *retry = true;
                break;
            }
            auto* node = object->spaces.find(uintptr_t(&space));
            auto* membership = node ? static_cast<SharedSpace*>(node->object) : nullptr;
            if (!membership && prepared) {
                membership = prepared;
                prepared = nullptr;
                object->spaces.insert(membership->index, uintptr_t(&space), membership);
            }
            if (membership) {
                ++membership->regions;
                ++object->mapping_records;
                region.shared_mapping = membership;
                break;
            }
        }
        auto* storage = metadata(sizeof(SharedSpace));
        if (!storage)
            break;
        prepared = new (storage) SharedSpace{{}, &space, object, 0};
    }
    memory::deallocate(prepared);
    return region.shared_mapping != nullptr;
}

// The per-space index avoids a full mapping-list scan and repeated allocation
// during reclaim. Existing memberships need no allocation (including splits).
bool prepare_cache_mapping(Region& region, cache::Object* object, Space& space,
                           bool* retry = nullptr) {
    if (!object)
        return true;
    auto& mappings = object->mappings;
    cache::MappedSpace* prepared = nullptr;
    for (;;) {
        {
            LockedIrq lock(mappings.lock);
            auto* node = mappings.spaces.find(uintptr_t(&space));
            auto* membership = node ? static_cast<cache::MappedSpace*>(node->object) : nullptr;
            if (!membership && mappings.retiring) {
                if (retry)
                    *retry = true;
                break;
            }
            if (!membership && prepared) {
                membership = prepared;
                prepared = nullptr;
                membership->object = object;
                membership->space = &space;
                (void)mappings.spaces.insert(membership->index, uintptr_t(&space), membership);
            }
            if (membership) {
                ++membership->references;
                __atomic_add_fetch(&mappings.regions, size_t(1), __ATOMIC_RELEASE);
                region.cache_mapping = membership;
                break;
            }
        }
        auto* storage = metadata(sizeof(cache::MappedSpace));
        if (!storage)
            break;
        prepared = new (storage) cache::MappedSpace;
    }
    if (prepared) {
        prepared->~MappedSpace();
        memory::deallocate(prepared);
    }
    return region.cache_mapping != nullptr;
}

void wait_cache_mapping(cache::Object& object) {
    object.mappings.changed.wait(
        [](void* pointer) {
            return !__atomic_load_n(&static_cast<cache::Mappings*>(pointer)->retiring,
                                    __ATOMIC_ACQUIRE);
        },
        &object.mappings);
}

void retire_mapping(Region& region) {
    if (auto* membership = region.cache_mapping) {
        auto& mappings = membership->object->mappings;
        bool retired = false;
        {
            LockedIrq lock(mappings.lock);
            if (region.mapping_space) {
                if (region.mapping_previous)
                    region.mapping_previous->mapping_next = region.mapping_next;
                else
                    membership->regions = region.mapping_next;
                if (region.mapping_next)
                    region.mapping_next->mapping_previous = region.mapping_previous;
            }
            __atomic_sub_fetch(&mappings.regions, size_t(1), __ATOMIC_RELEASE);
            if (!--membership->references) {
                (void)mappings.spaces.remove(membership->index);
                retired = true;
            }
            region.cache_mapping = nullptr;
            region.mapping_space = nullptr;
            region.mapping_previous = region.mapping_next = nullptr;
        }
        if (retired) {
            membership->~MappedSpace();
            memory::deallocate(membership);
        }
        return;
    }
    auto* membership = region.shared_mapping;
    if (!membership)
        return;
    bool last;
    {
        auto& object = *membership->object;
        LockedIrq guard(object.seal_lock);
        --object.mapping_records;
        last = !--membership->regions;
        if (last)
            object.spaces.remove(membership->index);
        region.shared_mapping = nullptr;
    }
    if (last)
        memory::deallocate(membership);
}

// Called under the object's membership lock, which excludes removal of the
// record pointing at this space. CAS cannot resurrect a retiring zero-ref space.
// The caller must release any successful pin outside the membership lock.
bool try_retain_mapped_space(Space& space) {
    auto references = __atomic_load_n(&space.references, __ATOMIC_ACQUIRE);
    while (references) {
        if (references == UINT32_MAX)
            debug::panic("user-vm", "space reference overflow during snapshot");
        if (__atomic_compare_exchange_n(&space.references, &references, references + 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return true;
    }
    return false;
}

// Owns only temporary space pins, never region pointers. A caller must close
// object publication separately before treating this as a complete resize set.
// Allocation/reclamation is outside seal_lock, including the final Space release.
class SharedMappingSnapshot {
    Space** spaces_ = nullptr;
    size_t count_ = 0;

public:
    SharedMappingSnapshot() = default;
    SharedMappingSnapshot(const SharedMappingSnapshot&) = delete;
    SharedMappingSnapshot& operator=(const SharedMappingSnapshot&) = delete;

    ~SharedMappingSnapshot() {
        for (size_t i = 0; i < count_; ++i)
            release_space(*spaces_[i]);
        memory::deallocate(spaces_);
    }

    bool capture(SharedObject& object) {
        if (spaces_)
            return false;
        // The resize gate excludes new spaces. Existing members may split,
        // unmap or exit; never retain a tree node across lock releases.
        size_t capacity;
        {
            LockedIrq guard(object.seal_lock);
            capacity = object.spaces.count();
        }
        if (capacity > SIZE_MAX / sizeof(Space*))
            return false;
        spaces_ = static_cast<Space**>(metadata((capacity ? capacity : 1) * sizeof(Space*)));
        if (!spaces_)
            return false;
        unsigned __int128 cursor = 0;
        for (;;) {
            LockedIrq guard(object.seal_lock);
            auto* node = object.spaces.lower_bound(cursor);
            if (!node)
                break;
            cursor = node->key + 1;
            auto* space = static_cast<SharedSpace*>(node->object)->space;
            if (count_ >= capacity)
                return false;
            if (try_retain_mapped_space(*space))
                spaces_[count_++] = space;
        }
        return true;
    }

    size_t count() const {
        return count_;
    }

    Space& operator[](size_t index) const {
        return *spaces_[index];
    }
};

void release_region(Region* region) {
    retire_mapping(*region);
    release_backing(*region->backing);
    memory::deallocate(region);
}

void insert_region(Space& space, Region& region) {
    if (region.cache_mapping && !region.mapping_space) {
        auto& membership = *region.cache_mapping;
        if (membership.space != &space)
            debug::panic("cache-vm", "cross-space region membership");
        LockedIrq lock(membership.object->mappings.lock);
        region.mapping_space = &space;
        region.mapping_next = membership.regions;
        if (membership.regions)
            membership.regions->mapping_previous = &region;
        membership.regions = &region;
    }
    if (!space.regions.insert(region)) {
        debug::panic("user-vm", "overlapping region publication");
    }
}

// At most two boundary splits are needed. Reserve both nodes before touching
// topology; committing cannot allocate or fail. The caller holds the exclusive topology lease.
class RegionSplits {
    Space& space_;
    Region* spare_[2]{};
    uintptr_t boundaries_[2];

public:
    RegionSplits(Space& space, uintptr_t begin, uintptr_t end)
        : space_(space), boundaries_{begin, end} {}

    ~RegionSplits() {
        for (auto* spare : spare_) {
            if (spare) {
                retire_mapping(*spare);
                memory::deallocate(spare);
            }
        }
    }

    bool prepare() {
        for (unsigned i = 0; i < 2; ++i) {
            const auto* region = space_.regions.find(boundaries_[i]);
            if (region && region->begin != boundaries_[i]) {
                auto* storage = metadata(sizeof(Region));
                if (!storage) {
                    return false;
                }
                spare_[i] = new (storage) Region;
                if (!prepare_mapping(*spare_[i], region->backing->shared, space_) ||
                    !prepare_cache_mapping(*spare_[i], region->backing->page_cache, space_))
                    return false;
            }
        }
        return true;
    }

    void commit() {
        for (unsigned i = 0; i < 2; ++i) {
            auto* tail = spare_[i];
            if (!tail) {
                continue;
            }
            auto* region = space_.regions.find(boundaries_[i]);
            auto* shared_mapping = tail->shared_mapping;
            auto* cache_mapping = tail->cache_mapping;
            *tail = {boundaries_[i],
                     region->end,
                     region->offset + boundaries_[i] - region->begin,
                     region->permissions,
                     region->backing,
                     region->protection_key};
            tail->shared_mapping = shared_mapping;
            tail->cache_mapping = cache_mapping;
            tail->omit_fork = region->omit_fork;
            tail->wipe_fork = region->wipe_fork;
            tail->pattern = region->pattern;
            tail->huge = region->huge;
            tail->memory_lock = region->memory_lock;
            tail->code = region->code;
            retain_backing(*tail->backing);
            space_.regions.remove(region->begin);
            region->end = boundaries_[i];
            insert_region(space_, *region);
            insert_region(space_, *tail);
            spare_[i] = nullptr;
        }
    }
};

void coalesce(Space& space, uintptr_t begin, uintptr_t end) {
    auto* node = space.regions.find(begin - 1);
    if (!node) {
        node = space.regions.lower_bound(begin);
    }
    while (node && node->begin <= end) {
        auto* next = space.regions.lower_bound(node->end);
        if (!next) {
            break;
        }
        if (node->end == next->begin && node->backing == next->backing &&
            node->permissions == next->permissions &&
            node->protection_key == next->protection_key && node->kind == next->kind &&
            node->omit_fork == next->omit_fork && node->wipe_fork == next->wipe_fork &&
            node->pattern == next->pattern && node->huge == next->huge &&
            node->memory_lock == next->memory_lock && node->code == next->code &&
            node->offset + node->end - node->begin == next->offset) {
            space.regions.remove(node->begin);
            space.regions.remove(next->begin);
            node->end = next->end;
            insert_region(space, *node);
            release_region(next);
        } else {
            node = next;
        }
    }
}

// A dead stream needs no per-binding object. Join adjacent reservations
// even when the leaf protections differ. A service region cannot be copied,
// remapped, protected or populated through ordinary VM operations. Only the
// immutable PTEs determine which of the two sink pages a stale pointer sees.
size_t history_charge(const Space& space) {
    return (space.stream_history + memory::page_size - 1) & ~(memory::page_size - 1);
}

void compact_stream(Space& space, Region& region) {
    constexpr size_t metadata_bytes = sizeof(Region) + sizeof(Backing);
    static_assert(metadata_bytes + sizeof(uint64_t) <= memory::page_size);
    const size_t pages = (region.end - region.begin) / memory::page_size;
    space.stream_history += metadata_bytes + pages * sizeof(uint64_t);
    space.regions.remove(region.begin);
    Region* adjacent[] = {space.regions.find(region.begin - 1), space.regions.find(region.end)};
    for (auto* neighbor : adjacent) {
        if (!neighbor || neighbor->kind != RegionKind::service ||
            !neighbor->backing->service_retired || !neighbor->backing->stream_sink)
            continue;
        space.regions.remove(neighbor->begin);
        if (neighbor->end == region.begin)
            region.begin = neighbor->begin;
        else
            region.end = neighbor->end;
        --space.service_reservations;
        space.stream_history -= metadata_bytes;
        release_region(neighbor);
    }
    region.permissions = read; // Any write permission remains local to a discard PTE.
    region.backing->bytes = region.end - region.begin;
    insert_region(space, region);
}

bool clone_regions(Space& child, const Space& parent, SharedObject*& retry, Backing*& file_retry,
                   uintptr_t inherited_shadow) {
    size_t inherited = history_charge(parent);
    for (auto* region = parent.regions.lower_bound(bottom); region;
         region = parent.regions.lower_bound(region->end)) {
        if (region->omit_fork)
            continue;
        if (region->kind == RegionKind::device) {
            return false;
        }
        if (region->kind == RegionKind::shadow_stack && region->begin != inherited_shadow)
            continue;
        if (region->kind == RegionKind::service) {
            // Raw fork also copies libc's cached pointers. Keep their addresses
            // reserved, but give the child zeroed, permanently closed storage.
            // Neither service bytes nor adapter authority cross this boundary.
            auto* closed = new_region(region->begin, region->end, region->permissions);
            if (!closed)
                return false;
            closed->kind = RegionKind::service;
            closed->backing->service_retired = true;
            closed->backing->stream_sink = region->backing->stream_sink;
            insert_region(child, *closed);
            ++child.service_reservations;
            if (closed->backing->stream_sink) {
                if (!region->backing->service_retired)
                    inherited += region->end - region->begin;
                compact_stream(child, *closed);
            }
            continue;
        }
        auto* storage = metadata(sizeof(Region));
        if (!storage) {
            return false;
        }
        auto* copy =
            new (storage) Region{region->begin,       region->end,     region->offset,
                                 region->permissions, region->backing, region->protection_key,
                                 region->kind};
        copy->pattern = region->pattern;
        copy->wipe_fork = region->wipe_fork;
        copy->huge = region->huge;
        copy->code = region->code == CodeState::draft ? CodeState::inherited : region->code;
        bool closing = false;
        if (!prepare_mapping(*copy, copy->backing->shared, child, &closing)) {
            if (closing) {
                retry = copy->backing->shared;
                retain_shared(*retry);
            }
            memory::deallocate(copy);
            return false;
        }
        if (!prepare_cache_mapping(*copy, copy->backing->page_cache, child, &closing)) {
            if (closing) {
                file_retry = copy->backing;
                retain_backing(*file_retry);
            }
            retire_mapping(*copy);
            memory::deallocate(copy);
            return false;
        }
        retain_backing(*copy->backing);
        insert_region(child, *copy);
    }
    // Fork prepaid the full parent charge. Only history and the two
    // private sink frames survive in this child's stream mappings.
    service_uncharge(child, inherited - history_charge(child));
    child.generation = parent.generation;
    return true;
}

void copy(void* destination, const void* source, size_t bytes) {
    x86::copy_ram(destination, source, bytes);
}

uint64_t* table(uint64_t physical) {
    // Only allocator-owned RAM/table frames reach this helper. Their permanent
    // direct-map alias needs no kernel-VM transaction (including futex reads).
    return reinterpret_cast<uint64_t*>(memory::direct_base + physical);
}

uint64_t new_table() {
#if TUNIX_SELF_TESTS
    if (!frame_budget)
        return 0;
    if (frame_budget != SIZE_MAX)
        --frame_budget;
#endif
    const auto physical = memory::pages.allocate();
    // Both empty page tables and fresh user frames must start fully zeroed.
    if (physical)
        __builtin_memset(table(physical), 0, memory::page_size);
    return physical;
}

uint64_t new_frame(workload::Controller* owner = nullptr, unsigned kind = workload::ordinary) {
    const auto physical = new_table();
    if (physical && !owned::create(physical, owner, kind)) {
        memory::pages.release(physical);
        return 0;
    }
    return physical;
}

// Only outer fault preparation may ask for no-filesystem direct reclaim.
// Page-table and eager/trusted allocation deliberately retain nonrecursive failure.
uint64_t fault_frame(workload::Controller* owner, unsigned kind = workload::ordinary) {
    // Restore/source fills share this headroom rule: reserving space only for
    // zero-fill leaves refaults able to exhaust executable/cache allocation.
#if TUNIX_SELF_TESTS
    if (frame_budget == SIZE_MAX)
#endif
        vm::pager::prepare_allocation();
    if (owner && !workload::has_room(owner, 4096)) {
        vm::pager::recover_workload(owner);
        if (!workload::has_room(owner, 4096)) {
            // Record an actual refusal without invoking machine-wide reclaim.
            if (!workload::reserve_memory(owner, 4096, kind))
                return 0;
            workload::release_memory(owner, 4096, kind);
        }
    }
    auto physical = new_frame(owner, kind);
    if (!physical && owner && !workload::has_room(owner, 4096))
        return 0;
#if TUNIX_SELF_TESTS
    if (frame_budget != SIZE_MAX)
        return physical;
#endif
    if (!physical && memory::drain_frame_caches())
        physical = new_frame(owner, kind);
    if (!physical && vm::pager::recover())
        physical = new_frame(owner, kind);
    return physical;
}

uint64_t adopt_file_frame(cache::FramePin&& pin) {
    return owned::adopt_cache(static_cast<cache::FramePin&&>(pin));
}

bool cached_frame(uint64_t physical) {
    return owned::cached(physical);
}

bool temporary_frame_pin(uint64_t physical) {
    return owned::pin(physical);
}

bool temporarily_pinned_frame(uint64_t physical) {
    return owned::pinned(physical);
}

bool seal_shadow_frame(uint64_t physical) {
    return owned::seal_shadow(physical);
}

bool exclusive_frame(uint64_t physical) {
    return owned::exclusive(physical);
}

void retain_frame(uint64_t physical) {
    owned::retain(physical);
}

void release_frame(uint64_t physical) {
    owned::release(physical);
}

bool pageable_frame(const Region& region) {
    return region.kind == RegionKind::ordinary &&
           (!region.backing->shared || region.backing->shared->pageable) &&
           !region.backing->file_shared;
}

// PTE ownership and alias publication are separate: reserve an alias before the
// PTE is visible, then withdraw it only after the final TLB acknowledgement.
bool map_frame(uint64_t physical, Space& space, uintptr_t address, const Region& region,
               bool* blocked = nullptr) {
    if (!owned::map(physical, space, address, pageable_frame(region), blocked))
        return false;
    if (region.memory_lock == MemoryLock::locked)
        owned::lock_mapping(physical, true);
    return true;
}

void unmap_frame(uint64_t physical, Space& space, uintptr_t address) {
    if (space.locked_bytes) {
        auto* region = space.regions.find(address);
        if (region && region->memory_lock == MemoryLock::locked)
            owned::lock_mapping(physical, false);
    }
    owned::unmap_and_release(physical, space, address);
}

uint64_t* leaf(Space& space, uintptr_t address, bool prepare = false) {
    auto* entries = table(space.root);
    for (unsigned shift = 39; shift > 12; shift -= 9) {
        auto& entry = entries[(address >> shift) & 511];
        auto value = __atomic_load_n(&entry, __ATOMIC_ACQUIRE);
        if (!(value & present)) {
            if (!prepare)
                return nullptr;
            auto* owner = space.budget();
            if (owner && !workload::reserve_memory(owner, 4096, workload::wired, 0))
                return nullptr;
            const auto physical = new_table();
            if (!physical) {
                workload::release_memory(owner, 4096, workload::wired, 0);
                return nullptr;
            }
            const auto prepared = physical | present | writable | user;
            // Different leaf domains may share an absent ancestor. Publish a
            // fully zeroed table once; the loser retires only its private frame.
            if (__atomic_compare_exchange_n(&entry, &value, prepared, false, __ATOMIC_RELEASE,
                                            __ATOMIC_ACQUIRE)) {
                value = prepared;
                if (owner)
                    __atomic_add_fetch(&space.table_bytes, 4096, __ATOMIC_RELAXED);
            } else {
                memory::pages.release(physical);
                workload::release_memory(owner, 4096, workload::wired, 0);
            }
        }
        if (shift == 39 && space.user_root)
            __atomic_store_n(&table(space.user_root)[(address >> 39) & 511], value,
                             __ATOMIC_RELEASE);
        if (shift == 21 && (value & pmd::large))
            return &pmd::deposit(space, address)[(address >> 12) & 511];
        entries = table(value & address_mask);
    }
    return &entries[(address >> 12) & 511];
}

// Seek only resident leaves; large untouched reservations cost no page scan.
// Ancestors stay live under the caller's topology lease.
uintptr_t next_resident(uint64_t physical, unsigned shift, uintptr_t prefix, uintptr_t begin,
                        uintptr_t end, bool include_evicted = false) {
    auto* entries = table(physical);
    const auto span = uintptr_t(1) << shift;
    unsigned first = begin > prefix ? unsigned((begin - prefix) >> shift) : 0;
    const unsigned count = shift == 39 ? 256 : 512;
    for (unsigned i = first; i < count; ++i) {
        const auto address = prefix + uintptr_t(i) * span;
        if (address >= end)
            break;
        const auto value = __atomic_load_n(&entries[i], __ATOMIC_ACQUIRE);
        if (shift == 12 && owned::entry_page(value)) {
            if (include_evicted)
                return address;
            continue; // Locator bits are never resident/inactive ownership flags.
        }
        if (!(value &
              (present | (shift == 12 ? inactive | (include_evicted ? image_evicted : 0) : 0))))
            continue;
        if (shift == 12)
            return address;
        if (shift == 21 && (value & pmd::large))
            return begin > address ? begin : address;
        const auto found =
            next_resident(value & address_mask, shift - 9, address, begin, end, include_evicted);
        if (found != end)
            return found;
    }
    return end;
}

// With exclusive topology the leaf pages cannot disappear. Skip absent
// subtrees as for next_resident(), then walk each populated 2 MiB span
// linearly. Nonpresent locators (including their embedded low bits) must
// never be mistaken for writable translations or resident frames.
template <typename Visit>
void visit_leaves(Space& space, uintptr_t start, uintptr_t end, bool include_evicted,
                  const Visit& visit) {
    while (start < end) {
        start = next_resident(space.root, 39, 0, start, end, include_evicted);
        if (start == end)
            break;
        auto* entry = leaf(space, start);
        auto limit = (start | ((1u << 21) - 1)) + 1;
        if (end < limit)
            limit = end;
        for (; start < limit; start += 4096, ++entry) {
            const auto value = __atomic_load_n(entry, __ATOMIC_ACQUIRE);
            if (!value)
                continue;
            if (owned::entry_page(value) || value == image_evicted) {
                if (!include_evicted)
                    continue;
            } else if (!(value & (present | inactive)))
                continue;
            visit(start, entry, value);
        }
    }
}

// A single shootdown retires arbitrary numbers of PTE changes under the
// topology writer. Preserve a targeted invalidation for the one-page case.
struct Invalidation {
    uintptr_t last = 0;
    size_t count = 0;

    void add(uintptr_t address) {
        last = address;
        ++count;
    }

    void complete(Space& space) const {
        if (count == 1)
            smp::shootdown(&last, 1, false, &space.active_cpus);
        else if (count)
            smp::shootdown(nullptr, 0, true, &space.active_cpus);
    }
};

// Requires exclusive topology and demotion of overlapping large leaves.
// Retirement cost scales with populated page tables, including compressed
// locators. One TLB gather covers the whole interval.
size_t retire_leaves(Space& space, uintptr_t begin, uintptr_t end) {
    // Nonpresent ownership tokens and the PTEs themselves provide
    // scratch space for a whole-extent TLB gather. This has no allocation
    // failure path. Keep every PFN owned until remote acknowledgements.
    Invalidation changed;
    uint64_t* single = nullptr;
    visit_leaves(space, begin, end, true, [&](auto at, auto* entry, auto value) {
        if (auto* page = owned::entry_page(value)) {
            *entry = 0;
            owned::unmap(*page, space, at);
            owned::release(*page);
            --space.paged_count;
        } else if (value == image_evicted) {
            *entry = 0;
        } else {
            __atomic_store_n(entry, (value & address_mask) | inactive, __ATOMIC_RELEASE);
            single = entry;
            changed.add(at);
        }
    });
    changed.complete(space);
    const auto retire = [&](auto at, auto* entry, auto value) {
        *entry = 0;
        unmap_frame(value & address_mask, space, at);
    };
    if (changed.count == 1)
        retire(changed.last, single, *single);
    else if (changed.count)
        visit_leaves(space, begin, end, false, retire);
    space.page_count -= changed.count;
    return changed.count;
}

bool page_range(uintptr_t address, size_t bytes) {
    return bytes && !(address & 4095) && !(bytes & 4095) && valid_range(address, bytes);
}

bool permissions_valid(unsigned permissions) {
    // x86 cannot expose writable/executable pages that are not readable.
    return !(permissions & ~7u) && (permissions & (write | execute)) != (write | execute);
}

bool populate_zero_locked(Space& space, Region& region) {
    const auto address = region.begin;
    const auto bytes = region.end - address;
    const auto permissions = region.permissions;
    size_t done = 0;
    for (; done < bytes; done += 4096) {
        auto* entry = leaf(space, address + done, true);
        if (!entry)
            break;
        const auto physical = new_frame(space.budget());
        if (!physical)
            break;
        if (!map_frame(physical, space, address + done, region)) {
            release_frame(physical);
            break;
        }
        __atomic_store_n(entry,
                         physical | (permissions ? present : inactive) | user |
                             (uint64_t(region.protection_key) << 59) |
                             ((permissions & write) ? writable : 0) |
                             ((permissions & execute) ? 0 : nx),
                         __ATOMIC_RELEASE);
        ++space.page_count;
    }
    if (done == bytes)
        return true;

    // The unpublished extent is rolled back as one transaction. Even failed
    // mappings can have cached translations if another thread shares this root.
    for (size_t offset = 0; offset < done;) {
        uint64_t frames[32];
        uintptr_t addresses[32];
        size_t count = 0;
        for (; offset < done && count < 32; offset += 4096) {
            auto* entry = leaf(space, address + offset);
            addresses[count] = address + offset;
            frames[count++] =
                __atomic_exchange_n(entry, uint64_t(0), __ATOMIC_ACQ_REL) & address_mask;
        }
        smp::shootdown(addresses, count, false, &space.active_cpus);
        for (size_t i = 0; i < count; ++i)
            unmap_frame(frames[i], space, addresses[i]);
        space.page_count -= count;
    }
    return false;
}

bool map_locked(Space& space, uintptr_t address, size_t bytes, unsigned permissions,
                bool lazy = false) {
    if (space.regions.first_overlap(address, address + bytes))
        return false;
    auto* region = new_region(address, address + bytes, permissions);
    if (!region)
        return false;
    if (!lazy && !populate_zero_locked(space, *region)) {
        release_region(region);
        return false;
    }
    insert_region(space, *region);
    ++space.generation;
    return true;
}

bool cow_locked(Space& space, uintptr_t address) {
    auto* entry = leaf(space, address);
    if (!entry || !(*entry & present) || !(*entry & cow))
        return false;
    if (space.huge.find(address & ~pmd::mask))
        return false; // Only the topology writer can split a shared PMD.
    const auto old = *entry;
    if (exclusive_frame(old & address_mask)) {
        __atomic_store_n(entry, (old & ~(cow | lazy_free)) | writable, __ATOMIC_RELEASE);
        address &= ~uintptr_t(4095);
        smp::shootdown(&address, 1, false, &space.active_cpus);
        return true;
    }
    return false; // Shared COW preparation must run outside VM locks.
}

// A private worker buffer is also stable under the topology reader. Only
// its owner can withdraw it, using the exclusive side and a TLB shootdown.
// Neither ordinary service control pages nor a fork child's inert VA qualify.
static bool service_buffer(const Region& region) {
    return region.kind == RegionKind::service && region.backing->service_buffer &&
           !region.backing->service_retired;
}

// Caller owns topology shared/exclusive plus this page's domain. Permission
// validation uses reservations, including pages with no resident PTE yet.
bool populate_locked(Space& space, uintptr_t address, bool output, bool instruction = false,
                     FaultResult* failure = nullptr, bool checked_copy = false) {
    const auto* region = space.regions.find(address);
    if (failure)
        *failure = region ? FaultResult::protection : FaultResult::unmapped;
    if (!region || !region->permissions || (output && !(region->permissions & write)) ||
        (instruction && !(region->permissions & execute)))
        return false;
    if (region->kind == RegionKind::device || region->kind == RegionKind::service) {
        if (!checked_copy || !service_buffer(*region))
            return false;
        // Only the trusted adapter installs borrowed PTEs. A checked copy
        // may use a live payload but can never fault it back in.
        const auto* pte = leaf(space, address);
        const auto flags = present | user | borrowed | (output ? writable : 0);
        return pte && (*pte & flags) == flags;
    }
    if (region->kind == RegionKind::shadow_stack) {
        const auto* entry = leaf(space, address);
        return !output && !instruction && entry && (*entry & present);
    }
    const auto& origin = *region->backing;
    const auto page_offset = region->offset + (address & ~uintptr_t(4095)) - region->begin;
    if (origin.shared && page_offset / 4096 >= (shared_size(*origin.shared) + 4095) / 4096) {
        if (failure)
            *failure = FaultResult::backing_eof;
        return false;
    }
    if (failure)
        *failure = origin.shared ? FaultResult::backing_allocation : FaultResult::allocation;
    auto* entry = leaf(space, address, true);
    if (!entry)
        return false;
    if (!(__atomic_load_n(entry, __ATOMIC_ACQUIRE) & present)) {
        if (owned::entry_page(*entry))
            return false;
        if (origin.data || origin.image.size() || origin.file_source)
            return false; // Source fills run only through prepare/unlock/revalidate.
        return false;     // First private/shared population belongs to unlocked preparation.
    }
    if (output && origin.file_shared && !(*entry & writable))
        return false;
    if (region->kind == RegionKind::ordinary)
        __atomic_fetch_or(entry, accessed, __ATOMIC_RELAXED);
    return !output || !(*entry & cow) || cow_locked(space, address);
}

// A present COW leaf that cannot upgrade in place needs unlocked preparation,
// not an allocation error. Reclaim can withdraw it before the outer dispatcher
// retries; returning a terminal error here would report a spurious OOM/SIGBUS.
FaultResult locked_fault_result(Space& space, uintptr_t address, bool output, bool instruction) {
    FaultResult failure;
    if (populate_locked(space, address, output, instruction, &failure))
        return FaultResult::resolved;
    const auto* entry = leaf(space, address);
    if (output && entry && (*entry & (present | cow)) == (present | cow))
        return FaultResult::retry;
    return failure;
}

uint64_t file_permissions(const Region& region, bool writer) {
    const bool copy = !region.backing->file_shared && (region.permissions & write);
    return present | user | (uint64_t(region.protection_key) << 59) |
           ((region.permissions & execute) ? 0 : nx) |
           (writer ? writable
            : copy ? cow
                   : 0);
}

bool file_pmd_eligible(const Space& space, const Region& region, uintptr_t base,
                       bool explicit_collapse = false) {
    const auto& backing = *region.backing;
    if (!backing.file_source || backing.file_source->pager || !backing.file_source->enter ||
        region.kind != RegionKind::ordinary || region.lock_publication ||
        region.memory_lock != MemoryLock::unlocked || region.huge == HugePolicy::exclude ||
        !region.permissions || (region.permissions & execute) ||
        (backing.file_shared && (region.permissions & write)) || (base & pmd::mask) ||
        base < region.begin || base + pmd::bytes > region.end ||
        ((region.offset + base - region.begin) & pmd::mask) || space.thp_disabled == 1)
        return false;
    if (explicit_collapse)
        return true;
    const auto mode = tuning::get(tuning::thp_file);
    const auto enabled = tuning::get(tuning::thp_enabled);
    if (!mode || !enabled || !tuning::get(tuning::thp_pmd_fault))
        return false;
    if (region.huge == HugePolicy::encourage)
        return true;
    // A sequential hint or two populated predecessors provide evidence of
    // demand. Merely having a large file or mapping is insufficient.
    return mode == 2 && enabled == 2 && !space.thp_disabled &&
           (region.pattern == TU_MADV_SEQUENTIAL ||
            (base >= region.begin + 8192 && (pmd::translation(space.root, base - 4096) & present) &&
             (pmd::translation(space.root, base - 8192) & present)));
}

// Like Linux do_fault_around/filemap_map_pages, a read fault may install
// neighbours already resident in the same mapping and leaf page table.
// Plan under topology, acquire owners outside VM locks under the filesystem
// layout lease, then revalidate before publication. Only large faults can request a cold extent.
// Shared pages stay read-only until their own write admission.
struct FileFaultWindow {
    uintptr_t first = 0, end = 0;
    uint64_t offset = 0;
    bool large = false;

    void plan(const Space& space, const Region& region, uintptr_t address) {
        const auto base = address & ~uintptr_t(cache::page_size - 1);
        if (file_pmd_eligible(space, region, base)) {
            first = base;
            end = first + pmd::bytes;
            offset = region.offset + first - region.begin;
            large = true;
            return;
        }
        const auto pages = tuning::get(tuning::fault_around_pages);
        if (pages <= 1 || region.memory_lock != MemoryLock::unlocked)
            return;
        const auto table = address & ~uintptr_t((1u << 21) - 1);
        const auto bytes = pages * cache::page_size;
        first = address - (address - table) % bytes;
        if (first < region.begin)
            first = region.begin;
        end = first + bytes;
        if (end > table + (1u << 21))
            end = table + (1u << 21);
        if (end > region.end)
            end = region.end;
        offset = region.offset + first - region.begin;
    }

    void install(Space& space, Backing& backing, uint64_t generation, uintptr_t address) const {
        auto& source = *backing.file_source;
        const auto demand = address & ~uintptr_t(cache::page_size - 1);
        const auto demanded = (offset + demand - first) / cache::page_size;
        for (auto at = first; at < end;) {
            const auto byte = offset + at - first;
            if (byte >= source.size)
                break;
            const auto start = at;
            const auto length = end - at < source.size - byte ? end - at : source.size - byte;
            const auto pages = 1 + (length - 1) / cache::page_size;
            const auto n = pages < cache::io_pages ? unsigned(pages) : cache::io_pages;
            cache::FramePin pins[cache::io_pages];
            cache::FramePin::try_range(source.cache, byte / cache::page_size, n, demanded, pins);
            uint64_t frames[cache::io_pages];
            for (unsigned i = 0; i < n; ++i) {
                frames[i] = pins[i] ? adopt_file_frame(static_cast<cache::FramePin&&>(pins[i])) : 0;
                pins[i].reset();
            }
            at += n * cache::page_size;
            {
                Guard topology(space, true);
                auto* region = space.regions.find(start);
                if (generation == space.generation && region && region->backing == &backing &&
                    region->begin <= first && region->end >= end &&
                    region->offset + first - region->begin == offset &&
                    region->memory_lock == MemoryLock::unlocked) {
                    const auto flags = file_permissions(*region, false);
                    // plan() stays within one leaf. Ancestors survive
                    // until exit and each actual PTE still has its guard.
                    auto* slots = leaf(space, start);
                    for (unsigned i = 0; slots && i < n; ++i) {
                        if (!frames[i])
                            continue;
                        const auto va = start + i * cache::page_size;
                        PageGuard page(space, va);
                        if (!slots[i]) {
                            slots[i] = frames[i] | flags;
                            frames[i] = 0;
                            __atomic_add_fetch(&space.page_count, size_t(1), __ATOMIC_RELAXED);
                        }
                    }
                }
            }
            for (unsigned i = 0; i < n; ++i)
                if (frames[i])
                    release_frame(frames[i]);
        }
        if (large) {
            // Only a fully contiguous set with matching PTE rights may
            // collapse. The ordinary page loans remain the ownership record.
            Guard topology(space);
            auto* region = space.regions.find(first);
            if (generation == space.generation && region && region->backing == &backing &&
                file_pmd_eligible(space, *region, first) && !space.huge.find(first)) {
                const bool promoted = pmd::promote(space, first);
                memory::record(promoted ? memory::Counter::file_pmd
                                        : memory::Counter::file_fallback);
            }
        }
    }
};

FaultResult populate_file(Space& space, uintptr_t address, bool output, bool instruction,
                          bool& redispatch) {
    storage_profile::Scope profile(output ? storage_profile::Phase::file_write_fault
                                          : storage_profile::Phase::file_read_fault,
                                   cache::page_size);
    unsigned allocation_retries = 0;
    for (;;) {
        Backing* b;
        FileFaultWindow neighbours;
        unsigned capacity = 1, read_ahead = 1;
        const auto base = address & ~uintptr_t(cache::page_size - 1);
        uint64_t offset, generation;
        {
            Guard lock(space, true);
            PageGuard page(space, address);
            auto* r = space.regions.find(address);
            if (!r)
                return FaultResult::unmapped;
            if (!r->permissions || (output && !(r->permissions & write)) ||
                (instruction && !(r->permissions & execute)))
                return FaultResult::protection;
            if (!r->backing->file_source) {
                redispatch = true;
                return FaultResult::unmapped;
            }
            auto* e = leaf(space, address);
            if (e && owned::entry_page(*e)) {
                redispatch = true;
                return FaultResult::unmapped;
            }
            if (e && (*e & present) && (!output || !r->backing->file_shared || (*e & writable)))
                return locked_fault_result(space, address, output, instruction);
            b = r->backing;
            // The logical pager holds its gate through neighbour installation
            // even on a read-only mount with no write admission callback.
            if (!output && r->pattern != TU_MADV_RANDOM &&
                (b->file_source->enter || b->file_source->pager)) {
                neighbours.plan(space, *r, address);
                if (r->pattern == TU_MADV_SEQUENTIAL) {
                    const auto window = tuning::get(tuning::readahead_pages);
                    const auto left = (r->end - base) / cache::page_size;
                    if (window)
                        read_ahead = unsigned(window < left ? window : left);
                }
            }
            if (output && r->pattern != TU_MADV_RANDOM && b->file_shared &&
                r->memory_lock == MemoryLock::unlocked && b->file_source->admit_overwrite) {
                // Never speculate across a protection/offset boundary or a
                // leaf page table. A short final window needs no new table.
                const auto limit = unsigned(tuning::get(tuning::page_mkwrite_pages));
                const auto left = (r->end - base) / cache::page_size;
                const auto ptes = 512u - unsigned((base >> 12) & 511u);
                capacity = left < limit ? unsigned(left) : limit;
                if (capacity > ptes)
                    capacity = ptes;
            }
            retain_backing(*b);
            offset = r->offset + (address & ~uintptr_t(4095)) - r->begin;
            generation = space.generation;
        }
        auto& source = *b->file_source;
        auto* domain = source.domain;
        auto* pager = source.pager;
        const bool writer = output && b->file_shared;
        vm::pager::prepare_allocation();
        uint64_t source_token = 0;
        if (source.enter ? source.enter(source.context, writer, source_token) != 0
                         : writer && domain && !domain->mutations->lock()) {
            release_backing(*b);
            return FaultResult::backing_allocation;
        }
        unsigned domain_token = 0;
        bool shared_domain = false;
        long error = -TU_EAGAIN;
        cache::FramePin pin;
        auto* pins = writer && domain ? domain->fault_pins : &pin;
        unsigned count = 1;
        bool retry = false;
        if (pager) {
            // A provider can fault its own ordinary pages or make a nested
            // syscall. Do not keep VM topology or an inode gate across it.
            const auto index = offset / cache::page_size;
            error = pager->populate(*b->file, index);
            pager->gate.lock();
            const bool populated = !error;
            if (!error && offset >= source.size)
                error = -TU_ENXIO;
            if (!error && writer)
                error = pager->dirty ? pager->dirty(*b->file, index, pin) : -TU_EACCES;
            else if (!error) {
                cache::Lease page;
                error = cache::acquire_resident(source.cache, index, page);
                if (!error && !page.pin_frame(pin))
                    error = -TU_ENOMEM;
            }
            // Retry only a local race to pin or dirty the page. A refusal
            // from the backing provider must not spin on its endpoint.
            retry = populated && error == -TU_EAGAIN;
        } else if (!writer && source.enter) {
            error = neighbours.large ? source.warm_folio(offset / 4096, read_ahead)
                                     : source.warm_demand(offset / 4096, read_ahead);
            domain->lock_shared(domain_token);
            shared_domain = true;
            if (!error) {
                cache::Lease lease;
                error = cache::acquire_resident(source.cache, offset / 4096, lease);
                if (!error && !lease.pin_frame(pin))
                    error = -TU_ENOMEM;
            }
        }
        if (!pager && error == -TU_EAGAIN) {
            if (shared_domain)
                domain->unlock_shared(domain_token);
            shared_domain = false;
            domain->lock();
            if (offset >= source.size)
                error = -TU_ENXIO;
            else if (writer) {
                // Only sustained sequential faults grow a write window.
                // The backend falls back to the requested page for a miss,
                // hole, partial page, journalled data or dirty pressure.
                if (b->write_frontier == offset && capacity > 1) {
                    const auto wanted = b->write_window * 2;
                    count = wanted < capacity ? wanted : capacity;
                }
                error = source.writable(offset / cache::page_size, pins, count);
            } else {
                cache::Lease lease;
                error = source.acquire(offset / 4096, lease);
                if (!error && !lease.pin_frame(pin))
                    error = -TU_ENOMEM;
            }
        }
        uint64_t frames[cache::io_pages];
        if (error)
            count = 0;
        for (unsigned i = 0; i < count; ++i) {
            frames[i] = adopt_file_frame(static_cast<cache::FramePin&&>(pins[i]));
            pins[i].reset();
        }
        auto result = error == -TU_ENXIO              ? FaultResult::backing_eof
                      : error == -TU_ENOMEM || !error ? FaultResult::allocation
                                                      : FaultResult::backing_allocation;
        {
            Guard lock(space, true);
            auto* r = space.regions.find(address);
            if (generation != space.generation || !r || r->backing != b ||
                r->offset + base - r->begin != offset || count * cache::page_size > r->end - base ||
                (writer && !(r->permissions & write))) {
                retry = true;
            } else if (count) {
                const auto flags = file_permissions(*r, writer);
                unsigned upgraded = 0, installed = 0;
                uintptr_t changed = 0;
                uint64_t* slots = nullptr;
                for (unsigned i = 0; i < count && frames[i]; ++i) {
                    const auto at = base + i * cache::page_size;
                    PageGuard page(space, at);
                    if (!i) {
                        slots = leaf(space, base, true);
                        if (!slots)
                            break;
                    }
                    // Admission limits this run to one page-table leaf.
                    auto* e = slots + i;
                    if (owned::entry_page(*e)) {
                        retry = !i;
                        break;
                    }
                    if (!(*e & present)) {
                        if (r->memory_lock == MemoryLock::locked)
                            owned::lock_mapping(frames[i], true);
                        *e = frames[i] | flags;
                        frames[i] = 0;
                        __atomic_add_fetch(&space.page_count, size_t(1), __ATOMIC_RELAXED);
                    } else if (writer) {
                        // A stale alias can never be upgraded by a fresh pin.
                        if ((*e & address_mask) != frames[i]) {
                            retry = !i;
                            break;
                        }
                        if (!(*e & writable)) {
                            *e |= writable;
                            changed = at;
                            ++upgraded;
                        }
                    }
                    if (!i) {
                        result = locked_fault_result(space, address, output, instruction);
                        if (result != FaultResult::resolved)
                            break;
                    }
                    ++installed;
                }
                if (upgraded == 1)
                    smp::shootdown(&changed, 1, false, &space.active_cpus);
                else if (upgraded)
                    smp::shootdown(nullptr, 0, true, &space.active_cpus);
                if (writer && installed) {
                    b->write_frontier = offset + installed * cache::page_size;
                    b->write_window = installed;
                }
            }
        }
        for (unsigned i = 0; i < count; ++i)
            if (frames[i])
                release_frame(frames[i]);
        pin.reset();
        if (result == FaultResult::resolved && !retry && neighbours.first < neighbours.end)
            neighbours.install(space, *b, generation, address);
        if (pager)
            pager->gate.unlock();
        else if (shared_domain)
            domain->unlock_shared(domain_token);
        else
            domain->unlock();
        if (source.leave)
            source.leave(source.context, writer, source_token);
        else if (writer && domain)
            domain->mutations->unlock();
        release_backing(*b);
        if (!retry && result == FaultResult::allocation && allocation_retries < 2 &&
            vm::pager::recover()) {
            ++allocation_retries;
            continue;
        }
        if (!retry)
            return result;
    }
}

// A source fill never retains a topology/page-domain lock. The backing pin
// prevents address reuse; generation and exact offset validation prevent stale
// data from being installed after unmap, protect or replacement at the same VA.
// Shared object slots retain descriptors, not PFNs. Never hold a slot domain or
// VM lease while restoring: a page collector may be draining another alias.
FaultResult populate_shared(Space& space, uintptr_t address, bool output, bool instruction) {
    for (;;) {
        Backing* backing = nullptr;
        owned::Ref source;
        uint64_t generation = 0, extent_generation = 0, index = 0;
        {
            Guard guard(space, true);
            PageGuard page(space, address);
            const auto* region = space.regions.find(address);
            if (!region || !region->backing->shared)
                return FaultResult::retry;
            if (!region->permissions || (output && !(region->permissions & write)) || instruction)
                return FaultResult::protection;
            auto& object = *region->backing->shared;
            index = (region->offset + (address & ~uintptr_t(4095)) - region->begin) / 4096;
            if (index >= (shared_size(object) + 4095) / 4096)
                return FaultResult::backing_eof;
            auto* entry = leaf(space, address);
            if (entry && owned::entry_page(*entry))
                return FaultResult::retry;
            if (entry && (*entry & present))
                return FaultResult::resolved;
            auto& domain = object.domain(index);
            if (!domain.lock.lock())
                debug::panic("shared-vm", "fault without thread");
            if (auto* slot = domain.find(index)) {
                owned::retain(*slot->page);
                source = owned::Ref(slot->page);
            }
            domain.lock.unlock();
            backing = region->backing;
            retain_backing(*backing);
            generation = space.generation;
            extent_generation = __atomic_load_n(&object.extent_generation, __ATOMIC_ACQUIRE);
        }
        SharedPage* candidate = nullptr;
        if (!source) {
            if (auto* storage = metadata(sizeof(SharedPage)))
                candidate = new (storage) SharedPage{};
            const auto physical =
                candidate ? fault_frame(backing->shared->controller, workload::ipc) : 0;
            if (physical) {
                source = owned::reference(physical);
                release_frame(physical); // Transfer initial ownership into the Ref.
                owned::shared(*source, backing->shared->pageable);
            }
        }
        if (!source || !vm::pager::restore(*source)) {
            KLOG(error, "pager", "shared restore/fill failed index=%u free-pages=%u", index,
                 uint64_t(memory::pages.free_pages()));
            memory::deallocate(candidate);
            release_backing(*backing);
            return FaultResult::backing_allocation;
        }
        owned::Pin pin(*source);
        if (!pin) {
            owned::wait(*source);
            memory::deallocate(candidate);
            release_backing(*backing);
            continue;
        }
        bool retry = false, resizing = false;
        FaultResult result = FaultResult::backing_allocation;
        {
            Guard guard(space, true);
            PageGuard page(space, address);
            const auto* region = space.regions.find(address);
            auto& object = *backing->shared;
            if (space.generation != generation || !region || region->backing != backing ||
                extent_generation != __atomic_load_n(&object.extent_generation, __ATOMIC_ACQUIRE) ||
                index >= (shared_size(object) + 4095) / 4096)
                retry = true;
            else {
                auto& domain = object.domain(index);
                if (!domain.lock.lock())
                    debug::panic("shared-vm", "slot publication without thread");
                resizing = __atomic_load_n(&object.resizing, __ATOMIC_ACQUIRE);
                auto* slot = domain.find(index);
                if (resizing || (slot ? slot->page != source.get() : !candidate))
                    retry = true;
                else {
                    if (!slot) {
                        domain.insert(*candidate, index, *source);
                        candidate = nullptr;
                    }
                    auto* entry = leaf(space, address, true);
                    if (entry && *entry)
                        retry = true;
                    else if (entry && map_frame(pin.physical(), space, address, *region)) {
                        owned::retain(*source); // PTE ownership, distinct from object and Pin.
                        *entry = pin.physical() | present | user | accessed |
                                 (uint64_t(region->protection_key) << 59) |
                                 ((region->permissions & write)
                                      ? (backing->private_copy ? cow : writable)
                                      : 0) |
                                 nx;
                        __atomic_add_fetch(&space.page_count, size_t(1), __ATOMIC_RELAXED);
                        result = output && backing->private_copy ? FaultResult::retry
                                                                 : FaultResult::resolved;
                    }
                }
                domain.lock.unlock();
            }
        }
        pin = {};
        memory::deallocate(candidate);
        if (resizing)
            wait_resize(*backing->shared);
        release_backing(*backing);
        if (!retry)
            return result;
    }
}

#include "user_folios.hpp"

FaultResult populate_nonfile(Space& space, uintptr_t address, bool output, bool instruction,
                             bool& redispatch) {
    for (;;) {
        Backing* origin = nullptr;
        uint64_t offset = 0, generation = 0, cache_generation = 0;
        bool cache_busy = false, advised = false;
        unsigned order = 0;
        {
            Guard guard(space, true);
            PageGuard page(space, address);
            const auto* region = space.regions.find(address);
            if (!region)
                return FaultResult::unmapped;
            if (!region->permissions || (output && !(region->permissions & write)) ||
                (instruction && !(region->permissions & execute)))
                return FaultResult::protection;
            if (region->backing->file_source) {
                redispatch = true;
                return FaultResult::unmapped;
            }
            auto* entry = leaf(space, address);
            if (entry && owned::entry_page(*entry))
                return FaultResult::retry;
            if ((entry && (*entry & present)) ||
                (region->kind != RegionKind::ordinary && region->kind != RegionKind::user_helper)) {
                return locked_fault_result(space, address, output, instruction);
            }
            origin = region->backing;
            if (!entry || !*entry) {
                advised = region->huge == HugePolicy::encourage;
                order = thp::fault_order(space, *region, address);
            }
            retain_backing(*origin);
            offset = region->offset + (address & ~uintptr_t(4095)) - region->begin;
            generation = space.generation;
            if (origin->page_cache) {
                LockedIrq lock(origin->page_cache->mappings.lock);
                cache_generation = origin->page_cache->mappings.generation;
                cache_busy = origin->page_cache->mappings.retiring;
            }
        }
        if (order && thp::fault(space, address, *origin, generation, order, advised)) {
            release_backing(*origin);
            return FaultResult::resolved;
        }
        if (origin->shared) {
            release_backing(*origin);
            return populate_shared(space, address, output, instruction);
        }
        if (cache_busy) {
            wait_cache_mapping(*origin->page_cache);
            release_backing(*origin);
            continue;
        }
        // Full source pages can borrow the canonical cache frame across unrelated
        // address spaces. Partial first/last pages must hide bytes outside this
        // segment, and BSS has no source bytes: prepare those privately, zeroed.
        const auto begin = offset > origin->page_offset ? offset : origin->page_offset;
        const auto file_end = origin->page_offset + origin->file_bytes;
        const auto end = offset + 4096 < file_end ? offset + 4096 : file_end;
        uint64_t physical = 0;
        bool shared_image = false;
        long source_error = -TU_ENOTSUP;
        // A mapping prepared without cache metadata must keep the private
        // fill path even if a later open creates a cache owner for this image.
        if (origin->page_cache && origin->image.size() && begin == offset && end == offset + 4096 &&
            !((origin->image_offset + begin - origin->page_offset) & 4095)) {
            cache::FramePin pin;
            vm::pager::prepare_allocation();
            for (unsigned attempt = 0;; ++attempt) {
                source_error =
                    origin->image.pin_page(origin->image_offset + begin - origin->page_offset, pin);
                if (source_error != -TU_ENOMEM || attempt == 2 || !vm::pager::recover())
                    break;
            }
            if (!source_error) {
                for (unsigned attempt = 0;; ++attempt) {
                    physical = adopt_file_frame(static_cast<cache::FramePin&&>(pin));
                    if (physical || attempt == 2 || !vm::pager::recover())
                        break;
                }
                shared_image = true;
            }
        }
        if (source_error == -TU_ENOTSUP) {
            physical = fault_frame(space.budget());
            if (physical && begin < end) {
                auto* destination = reinterpret_cast<uint8_t*>(table(physical)) + begin - offset;
                if (origin->image.size()) {
                    if (auto error =
                            origin->image.read(origin->image_offset + begin - origin->page_offset,
                                               destination, end - begin)) {
                        source_error = error;
                        release_frame(physical);
                        physical = 0;
                    }
                } else {
                    copy(destination, origin->data + begin - origin->page_offset, end - begin);
                }
            }
        }
#if TUNIX_SELF_TESTS || TUNIX_EXT2_TEST
        if (physical && __atomic_load_n(&fault_prepared, __ATOMIC_ACQUIRE))
            if (auto* prepared = __atomic_exchange_n(&fault_prepared, nullptr, __ATOMIC_ACQ_REL)) {
                auto* resume = fault_resume;
                prepared->signal();
                resume->wait();
            }
#endif
        bool retry = false, registered = false;
        owned::Ref rollback;
        FaultResult result =
            source_error && source_error != -TU_ENOTSUP && source_error != -TU_ENOMEM
                ? FaultResult::backing_allocation
                : FaultResult::allocation;
        {
            Guard guard(space, true);
            PageGuard page(space, address);
            const auto* region = space.regions.find(address);
            if (space.generation != generation || !region || region->backing != origin ||
                region->offset + (address & ~uintptr_t(4095)) - region->begin != offset) {
                retry = true;
            } else {
                auto* entry = leaf(space, address, physical != 0);
                if (entry && owned::entry_page(*entry)) {
                    retry = true; // Another fill won and was paged out during preparation.
                } else if (entry && ((*entry & present) || physical)) {
                    if (!(*entry & present) &&
                        !(registered = map_frame(physical, space, address, *region))) {
                        // Failed alias admission leaves the PTE and original bytes intact.
                    } else if (!(*entry & present)) {
                        // Prepare ancestors before the spinlock. Only final PTE
                        // publication is serialized against reclaim admission.
                        auto publish = [&] {
                            if (*entry == image_evicted)
                                __atomic_add_fetch(&image_metrics[5], uint64_t(1),
                                                   __ATOMIC_RELAXED);
                            __atomic_store_n(entry,
                                             physical | present | user |
                                                 (uint64_t(region->protection_key) << 59) |
                                                 ((region->permissions & write)
                                                      ? (shared_image ? cow : writable)
                                                      : 0) |
                                                 ((region->permissions & execute) ? 0 : nx),
                                             __ATOMIC_RELEASE);
                            if (origin->image.size())
                                __atomic_add_fetch(&image_metrics[shared_image ? 1 : 2],
                                                   uint64_t(1), __ATOMIC_RELAXED);
                            else
                                memory::record(memory::Counter::zero_pages);
                            thp::consider(space, *region, address | 4095);
                            physical = 0;
                            __atomic_add_fetch(&space.page_count, size_t(1), __ATOMIC_RELAXED);
                        };
                        if (origin->page_cache) {
                            auto& mappings = origin->page_cache->mappings;
                            LockedIrq lock(mappings.lock);
                            if (mappings.retiring || mappings.generation != cache_generation) {
                                retry = true;
                                __atomic_add_fetch(&image_metrics[8], uint64_t(1),
                                                   __ATOMIC_RELAXED);
                            } else
                                publish();
                        } else
                            publish();
                    }
                    if (!retry && (!physical || (*entry & present)))
                        result = locked_fault_result(space, address, output, instruction);
                }
            }
            // Failed cache-epoch publication can leave an alias reservation.
            // Capture its descriptor while this topology lease still prevents
            // withdrawal; a collector may retire the PFN after we unlock.
            if (physical && registered) {
                if (region->memory_lock == MemoryLock::locked)
                    owned::lock_mapping(physical, false);
                rollback = owned::reference(physical);
            }
        }
        if (physical) {
            if (registered) {
                if (!rollback)
                    debug::panic("user-vm", "missing prepared rollback owner");
#if TUNIX_SELF_TESTS
                if (auto hook =
                        __atomic_exchange_n(&fault_rollback_hook, nullptr, __ATOMIC_ACQ_REL))
                    hook(*rollback, fault_rollback_context);
#endif
                owned::unmap(*rollback, space, address);
                owned::release(*rollback); // Original prepared PTE reference, independent of PFN.
            } else
                release_frame(physical);
        }
        release_backing(*origin);
        if (!retry) {
            if (result == FaultResult::backing_allocation)
                KLOG(error, "pager", "image fault address=%x errno=%u free-pages=%u",
                     uint64_t(address), uint64_t(-source_error),
                     uint64_t(memory::pages.free_pages()));
            return result;
        }
    }
}

// Pin the old readonly contents, prepare a private replacement without VM locks,
// then revalidate the exact PTE as well as the VMA generation. A concurrent writer
// may have won without editing topology; never overwrite that writer's new bytes.
FaultResult populate_cow(Space& space, uintptr_t address, bool& handled) {
    for (;;) {
        handled = false;
        Backing* backing = nullptr;
        owned::Ref source;
        owned::Pin source_pin;
        uint64_t original = 0, generation = 0;
        {
            Guard guard(space, true);
            PageGuard page(space, address);
            const auto* region = space.regions.find(address);
            auto* entry = leaf(space, address);
            if (!region || !(region->permissions & write) || !entry ||
                (*entry & (present | cow)) != (present | cow))
                return FaultResult::unmapped;
            if (!space.huge.find(address & ~pmd::mask)) {
                handled = true;
                if (cow_locked(space, address))
                    return FaultResult::resolved;
                original = *entry;
                source = owned::reference(original & address_mask);
                if (!source)
                    debug::panic("user-vm", "lost COW descriptor");
                source_pin = owned::Pin(*source);
                if (source_pin) {
                    backing = region->backing;
                    retain_backing(*backing);
                    generation = space.generation;
                }
            }
        }
        if (!handled) {
            // A write diverges only the faulting 4 KiB page. Never upgrade
            // a reader lease in place, and recheck COW after taking the writer.
            Guard guard(space);
            pmd::split(space, address, address + 1);
            continue;
        }
        if (!source_pin) {
            owned::wait(*source); // Admission closed; release VM locks before waiting.
            continue;
        }
        auto physical = fault_frame(space.budget());
        if (physical)
            copy(table(physical), table(source_pin.physical()), 4096);
        bool retry = false;
        FaultResult result = FaultResult::allocation;
        {
            Guard guard(space, true);
            PageGuard page(space, address);
            const auto* region = space.regions.find(address);
            auto* entry = leaf(space, address);
            constexpr uint64_t identity = address_mask | present | cow;
            if (space.generation != generation || !region || region->backing != backing || !entry ||
                space.huge.find(address & ~pmd::mask) ||
                (*entry & identity) != (original & identity))
                retry = true;
            else if (physical && map_frame(physical, space, address, *region)) {
                *entry = physical | ((*entry & ~(address_mask | cow | lazy_free)) | writable);
                physical = 0;
                auto aligned = address & ~uintptr_t(4095);
                smp::shootdown(&aligned, 1, false, &space.active_cpus);
                memory::record(memory::Counter::cow_copies);
                unmap_frame(original & address_mask, space, address);
                if (backing->image.size())
                    __atomic_add_fetch(&image_metrics[3], uint64_t(1), __ATOMIC_RELAXED);
                result = FaultResult::resolved;
            }
        }
        if (physical)
            release_frame(physical);
        source_pin = {};
        release_backing(*backing);
        if (!retry)
            return result;
    }
}

// The PTE owns a logical descriptor reference even when it owns no resident
// translation. Keep that identity through restoration and revalidate before use.
FaultResult populate_paged(Space& space, uintptr_t address, bool output, bool instruction,
                           bool& handled) {
    for (;;) {
        handled = false;
        owned::Ref page;
        Backing* backing = nullptr;
        uint64_t generation = 0, token = 0;
        {
            Guard guard(space, true);
            PageGuard domain(space, address);
            auto* entry = leaf(space, address);
            auto* descriptor = entry ? owned::entry_page(*entry) : nullptr;
            if (!descriptor)
                return FaultResult::unmapped;
            handled = true;
            const auto* region = space.regions.find(address);
            if (!region || !region->permissions || (output && !(region->permissions & write)) ||
                (instruction && !(region->permissions & execute)))
                return FaultResult::protection;
            owned::retain(*descriptor);
            page = owned::Ref(descriptor);
            token = *entry;
            generation = space.generation;
            backing = region->backing;
            retain_backing(*backing);
        }
        if (!vm::pager::restore(*page)) {
            release_backing(*backing);
            return FaultResult::allocation;
        }
        owned::Pin pin(*page);
        if (!pin) {
            owned::wait(*page);
            release_backing(*backing);
            continue;
        }
        bool retry = false;
        {
            Guard guard(space, true);
            PageGuard domain(space, address);
            auto* entry = leaf(space, address);
            const auto* region = space.regions.find(address);
            if (space.generation != generation || !region || region->backing != backing || !entry ||
                *entry != token)
                retry = true;
            else {
                if (region->memory_lock == MemoryLock::locked)
                    owned::lock_mapping(pin.physical(), true);
                // Always restore private writable mappings COW. Other aliases
                // may still be nonresident, so present-map count is insufficient.
                *entry =
                    pin.physical() | present | user | accessed |
                    (uint64_t(region->protection_key) << 59) |
                    ((region->permissions & write) ? (backing->shared_writes() ? writable : cow)
                                                   : 0) |
                    ((region->permissions & execute) ? 0 : nx);
                __atomic_add_fetch(&space.page_count, size_t(1), __ATOMIC_RELAXED);
                __atomic_sub_fetch(&space.paged_count, size_t(1), __ATOMIC_RELAXED);
            }
        }
        pin = {};
        release_backing(*backing);
        if (!retry)
            return FaultResult::resolved;
    }
}

// Concurrent unmap/replacement may switch source types during preparation.
// Retry dispatch outside all VM locks instead of reporting a spurious SIGSEGV.
FaultResult populate(Space& space, uintptr_t address, bool output, bool instruction = false,
                     bool stack_growth = true) {
    for (;;) {
        // An optimistic leaf observation selects the uncommon preparation path.
        // Handlers revalidate under topology; source publication also detects a
        // token appearing after this observation, so no descriptor is borrowed here.
        const auto value = pmd::translation(space.root, address);
        if (owned::entry_page(value)) {
            bool paged = false;
            const auto page_result = populate_paged(space, address, output, instruction, paged);
            if (paged) {
                if (page_result == FaultResult::resolved && output)
                    continue; // Finish COW after dropping the pager pin.
                return page_result;
            }
        }
        if (output && (value & (present | cow)) == (present | cow)) {
            bool handled = false;
            const auto result = populate_cow(space, address, handled);
            if (handled)
                return result;
        }
        bool file = false;
        auto result = populate_nonfile(space, address, output, instruction, file);
        if (result == FaultResult::retry)
            continue;
        if (!file) {
            if (stack_growth && !instruction &&
                (result == FaultResult::unmapped || result == FaultResult::protection) &&
                grow_main_stack(space, address, main_stack_limit(space)))
                continue;
            if (output && result != FaultResult::resolved) {
                bool handled = false;
                const auto cow_result = populate_cow(space, address, handled);
                if (handled)
                    return cow_result;
            }
            return result;
        }
        bool redispatch = false;
        result = populate_file(space, address, output, instruction, redispatch);
        if (result == FaultResult::retry)
            continue;
        if (!redispatch) {
            if (output && result != FaultResult::resolved) {
                bool handled = false;
                const auto cow_result = populate_cow(space, address, handled);
                if (handled)
                    return cow_result;
            }
            return result;
        }
    }
}

void destroy_table(Space& space, uint64_t physical, unsigned shift, uintptr_t prefix = 0) {
    auto* entries = table(physical);
    const unsigned count = shift == 39 ? 256 : 512;
    for (unsigned i = 0; i < count; ++i) {
        const auto entry = entries[i];
        if (shift == 12)
            if (auto* page = owned::entry_page(entry)) {
                owned::unmap(*page, space, prefix | (uintptr_t(i) << shift));
                owned::release(*page);
                --space.paged_count;
                continue;
            }
        if (!(entry & (present | (shift == 12 ? inactive : 0))))
            continue;
        if (shift == 12) {
            if (!(entry & borrowed)) {
                unmap_frame(entry & address_mask, space, prefix | (uintptr_t(i) << shift));
            }
        } else
            destroy_table(space, entry & address_mask, shift - 9, prefix | (uintptr_t(i) << shift));
    }
    memory::pages.release(physical);
}

bool clone_table(Space& child, Space& parent, uint64_t physical, unsigned shift, uintptr_t prefix,
                 owned::Ref& waiting) {
    auto* entries = table(physical);
    const unsigned count = shift == 39 ? 256 : 512;
    for (unsigned i = 0; i < count; ++i) {
        auto entry = __atomic_load_n(&entries[i], __ATOMIC_ACQUIRE);
        const auto address = prefix | (uintptr_t(i) << shift);
        const Region* original = nullptr;
        if (entry && (shift == 12 || (shift == 21 && (entry & pmd::large)))) {
            original = parent.regions.find(address);
            if (original && (original->omit_fork || original->wipe_fork))
                continue; // Includes compressed tokens and image markers.
        }
        if (shift == 12)
            if (auto* page = owned::entry_page(entry)) {
                auto* destination = leaf(child, prefix | (uintptr_t(i) << shift), true);
                if (!destination)
                    return false;
                bool blocked = false;
                if (!owned::map(*page, child, prefix | (uintptr_t(i) << shift), true, &blocked)) {
                    if (blocked) {
                        owned::retain(*page);
                        waiting = owned::Ref(page);
                    }
                    return false;
                }
                owned::retain(*page);
                *destination = entry;
                ++child.paged_count;
                continue; // Logical ownership only; no decompression or resident-RSS charge.
            }
        if (shift == 12 && entry == image_evicted) {
            auto* destination = leaf(child, prefix | (uintptr_t(i) << shift), true);
            if (!destination)
                return false;
            *destination = image_evicted;
            continue;
        }
        if (!(entry & (present | (shift == 12 ? inactive : 0))))
            continue;
        if (shift != 12) {
            if (shift == 21 && (entry & pmd::large)) {
                if (!original)
                    return false;
                if (!original->backing->shared_writes() && !original->backing->file_shared)
                    pmd::write_protect_fork(parent, address);
                const auto pt = uintptr_t(pmd::deposit(parent, address)) - memory::direct_base;
                if (!clone_table(child, parent, pt, 12, address, waiting))
                    return false;
                // Promotion metadata is optional. The ordinary child PTEs
                // are already complete and independently own their aliases.
                (void)pmd::promote(child, address, true);
                continue;
            }
            if (!clone_table(child, parent, entry & address_mask, shift - 9, address, waiting))
                return false;
            continue;
        }
        if (original && original->kind == RegionKind::shadow_stack && !child.regions.find(address))
            continue;
        if (original && original->kind == RegionKind::service) {
            auto* destination = leaf(child, address, true);
            if (!destination)
                return false;
            if (original->backing->stream_sink) {
                // Never copy the parent's writable discard bytes.
                const auto sink = child.stream_sink[(entry & writable) != 0];
                if (!sink)
                    return false;
                *destination = sink | present | user | nx | borrowed | (entry & writable);
                ++child.page_count;
                ++child.stream_aliases[(entry & writable) != 0];
                continue;
            }
            const auto closed = new_frame(child.budget(), workload::ipc);
            if (!closed)
                return false;
            if (!map_frame(closed, child, address, *child.regions.find(address))) {
                release_frame(closed);
                return false;
            }
            // Zero is the transport's permanently closed state. Preserve only
            // user read/write access; no live bytes, borrowed ownership or COW.
            *destination = closed | present | user | nx | (entry & writable);
            ++child.page_count;
            continue;
        }
        if (original && original->kind == RegionKind::kernel_page) {
            auto* destination = leaf(child, address, true);
            if (!destination || !(entry & borrowed) || (entry & writable))
                return false;
            *destination = entry;
            ++child.page_count;
            continue; // Permanent kernel-owned RAM; no frame reference or COW.
        }
        if (entry & borrowed)
            return false; // Device mappings cannot be inherited.
        auto* destination = leaf(child, address, true);
        if (!destination)
            return false;
        const auto* region = child.regions.find(address);
        if (region && region->kind == RegionKind::shadow_stack) {
            const auto physical = new_frame(child.budget());
            if (!physical)
                return false;
            copy(table(physical), table(entry & address_mask), 4096);
            if (!seal_shadow_frame(physical)) {
                release_frame(physical);
                return false;
            }
            if (!map_frame(physical, child, address, *region)) {
                release_frame(physical);
                return false;
            }
            *destination = physical | (entry & ~address_mask);
            ++child.page_count;
            continue;
        }
        if ((entry & writable) &&
            !(region && (region->backing->shared_writes() || region->backing->file_shared))) {
            entry = (entry & ~(writable | (1ull << 6))) | cow;
            __atomic_store_n(&entries[i], entry, __ATOMIC_RELEASE);
        }
        bool blocked = false;
        if (!map_frame(entry & address_mask, child, address, *region, &blocked)) {
            if (blocked)
                waiting = owned::reference(entry & address_mask);
            return false;
        }
        retain_frame(entry & address_mask);
        *destination = entry;
        ++child.page_count;
    }
    return true;
}

// A writable, private anonymous leaf cannot be replaced under a topology
// reader: shared-side faults can only install missing leaves or break COW.
// Compression, fork, permission changes and withdrawal all need a writer.
// Synchronize with in-progress installs one domain at a time. No VM lock is
// waited on here: the cache already holds its ordered contents leases.
long transfer_resident(Space& space, uintptr_t address, const vfs::ResidentIo& io) {
    constexpr size_t page = 4096;
    constexpr auto limit = vfs::ReadBuffer::capacity;
    if (!io.bytes || io.bytes > limit || io.within >= page || !valid_range(address, io.bytes))
        return -TU_EAGAIN;
    unsigned token;
    if (!space.topology.try_lock_shared(token))
        return -TU_EAGAIN;

    struct Reader {
        Space& space;
        unsigned token;

        ~Reader() {
            space.topology.unlock_shared(token);
        }
    } reader{space, token};

    if (__atomic_load_n(&space.resize_blocks, __ATOMIC_ACQUIRE))
        return -TU_EAGAIN;
    const auto* region = space.regions.find(address);
    if (!region || address + io.bytes > region->end ||
        (region->kind != RegionKind::ordinary && !service_buffer(*region)) ||
        region->permissions != (read | write) || region->protection_key ||
        region->code != CodeState::none || !region->backing)
        return -TU_EAGAIN;
    const auto& backing = *region->backing;
    if (backing.shared || backing.file_source || backing.page_cache || backing.image.size() ||
        backing.data || (backing.device_owner && !service_buffer(*region)))
        return -TU_EAGAIN;

    // The transfer window can straddle one extra page at an unaligned VA.
    uint8_t* aliases[limit / page + 1];
    const auto first = address / page;
    const auto count = (address % page + io.bytes + page - 1) / page;
    for (size_t i = 0; i < count; ++i) {
        auto& lock = space.domains[(first + i) % Space::domain_count].mutex;
        if (!lock.try_lock())
            return -TU_EAGAIN;
        auto* entry = leaf(space, (first + i) * page);
        const auto value = entry ? __atomic_load_n(entry, __ATOMIC_ACQUIRE) : 0;
        constexpr auto required = present | user | writable;
        const auto expected = required | (service_buffer(*region) ? borrowed : 0);
        if ((value & (required | cow | borrowed)) != expected) {
            lock.unlock();
            return -TU_EAGAIN;
        }
        if (!(value & accessed))
            __atomic_fetch_or(entry, accessed, __ATOMIC_RELAXED);
        aliases[i] = reinterpret_cast<uint8_t*>(table(value & address_mask));
        lock.unlock();
    }

    // Only a fully preflighted window can publish an inode change or dirty
    // cache versions. Neither side can now fault or alias the other.
    if (io.prepare)
        if (auto error = io.prepare(io.context))
            return error;
    storage_profile::Scope profile(storage_profile::Phase::user_direct, io.bytes);
    for (size_t done = 0; done < io.bytes;) {
        const auto u = address % page + done, f = io.within + done;
        auto* ram = aliases[u / page] + u % page;
        auto* file = io.pages[f / page] + f % page;
        auto amount = page - (u % page > f % page ? u % page : f % page);
        if (amount > io.bytes - done)
            amount = io.bytes - done;
        if (io.prepare)
            copy(file, ram, amount);
        else
            copy(ram, file, amount);
        done += amount;
    }
    return 0;
}

bool transfer(Space& space, uintptr_t address, void* buffer, size_t bytes, bool output) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::user_copy, bytes);
    if (!bytes)
        return true;
    if (!valid_range(address, bytes))
        return false;
    for (;;) {
        uintptr_t missing = 0;
        {
            Guard guard(space, true);
            // Preflight source-backed misses before beginning the copy. Once
            // ready, retain topology for the entire transfer as before: fork
            // cannot make a destination frame COW halfway through copyout.
            for (size_t offset = 0; offset < bytes;) {
                const auto at = address + offset;
                const auto* region = space.regions.find(at);
                if (!region || region->kind == RegionKind::stack_guard) {
                    // Stack expansion and its process-limit snapshot must run
                    // after releasing this topology reader (also for copyout).
                    missing = at;
                    break;
                }
                if (region->kind == RegionKind::device ||
                    (region->kind == RegionKind::service && !service_buffer(*region)) ||
                    !region->permissions || (output && !(region->permissions & write)))
                    return false;
                {
                    const auto* entry = leaf(space, at);
                    if (!entry || !(__atomic_load_n(entry, __ATOMIC_ACQUIRE) & present) ||
                        (output && ((*entry & cow) ||
                                    (region->backing->file_shared && !(*entry & writable))))) {
                        missing = at;
                        break;
                    }
                }
                const auto chunk = size_t(4096 - (at & 4095));
                offset += chunk < bytes - offset ? chunk : bytes - offset;
            }
            if (!missing) {
                auto* cursor = static_cast<uint8_t*>(buffer);
                for (size_t offset = 0; offset < bytes;) {
                    PageGuard page(space, address + offset);
                    const auto at = address + offset;
                    if (!populate_locked(space, at, output, false, nullptr, true))
                        return false;
                    const auto* entry = leaf(space, at);
                    auto* alias = reinterpret_cast<uint8_t*>(table(*entry & address_mask)) +
                                  ((address + offset) & 4095);
                    auto chunk = size_t(4096 - ((address + offset) & 4095));
                    if (chunk > bytes - offset)
                        chunk = bytes - offset;
                    if (output)
                        copy(alias, cursor + offset, chunk);
                    else
                        copy(cursor + offset, alias, chunk);
                    offset += chunk;
                }
                return true;
            }
        }
        // Prepare the remaining pages in a linear pass. Restarting the prefix
        // after every cold anonymous page would make large first-touch copies
        // quadratic. The next locked preflight still rechecks the whole range.
        for (auto at = missing; at < address + bytes;) {
            if (populate(space, at, output) != FaultResult::resolved)
                return false;
            const auto step = size_t(4096 - (at & 4095));
            if (step >= address + bytes - at)
                break;
            at += step;
        }
    }
}
}

namespace {
// Four-level x86 user addresses span 128 TiB. Each starting point has
// 31 bits of page offset entropy before ELF or large-page alignment.
// These windows are search preferences, never reservations or limits.
constexpr uintptr_t window = (top + memory::page_size) / 16;
static_assert(!(window & (window - 1)) && unsigned(Arena::count) < 15);

uintptr_t placement(Arena group, uint64_t entropy) {
    return unsigned(group) * window + (entropy & (window - memory::page_size));
}

uintptr_t find_mapping(Space& space, uintptr_t hint, size_t bytes, Arena arena,
                       size_t alignment = memory::page_size) {
    const auto requested = hint & ~uintptr_t(4095);
    const auto start = hint && valid_range(requested, bytes) ? requested : space.layout[arena].next;
    auto at = space.regions.find_aligned_gap(start, top, bytes, alignment);
    if (!at)
        at = space.regions.find_aligned_gap(bottom, top, bytes, alignment);
    return at;
}

void placed(Space& space, Region& region, Arena arena, uintptr_t hint = 0) {
    // A deliberate low address must never reset the next heap/mmap search.
    if (hint)
        return;
    region.backing->arena = arena;
    auto& cursor = space.layout[arena];
    cursor.next = region.end < top ? region.end : cursor.start;
}
}

void UserLayout::initialize() {
    uint64_t bits[unsigned(Arena::count)]{};
    seeded = TUNIX_USER_ASLR && random::bytes(bits, sizeof(bits));
    for (unsigned i = 1; i < unsigned(Arena::count); ++i) {
        auto& cursor = cursors[i];
        cursor.start = cursor.next = placement(Arena(i), bits[i]);
    }
    stack_ceiling = stack_top - (bits[0] & (window / 8 - memory::page_size));
}

bool visit_regions(Space& space, void* context,
                   bool (*visit)(void*, const Region&, bool, const char*)) {
    Guard guard(space, true);
    // In-order AVL traversal. Depth is logarithmic in the charged region count.
    const auto walk = [&](const auto& self, const Region* node) -> bool {
        if (!node)
            return true;
        const auto* b = node->backing;
        return self(self, node->left) &&
               visit(context, *node, b && (b->file_shared || b->shared_writes()),
                     b ? b->guest_name : nullptr) &&
               self(self, node->right);
    };
    return walk(walk, space.regions.root());
}

bool valid_range(uintptr_t address, size_t bytes) {
    return address >= bottom && address < top && bytes <= top - address;
}

void prepare_entry(Space& space) {
    auto& cpu = x86::current_cpu();
    if (cpu.user_space)
        debug::panic("user-vm", "nested space entry");
    space.active_cpus.set(cpu.id.value);
    cpu.user_space = &space;
    x86::recycle_user_tag();
    cpu.user_cr3 = space.user_root | (cpu.pcid_mode ? (1ull << 63) | 1 : 0);
    // A CPU missed by an earlier shootdown subsequently loads CR3 with a full
    // flush. It cannot reuse translations from before this publication.
}

void finish_leave() {
    auto& cpu = x86::current_cpu();
    if (auto* space = cpu.user_space) {
        cpu.user_space = nullptr;
        space->active_cpus.clear(cpu.id.value);
    }
}

void replace_current(Space& space) {
    auto& cpu = x86::current_cpu();
    auto* previous = cpu.user_space;
    space.active_cpus.set(cpu.id.value);
    cpu.kernel_cr3 = space.root;
    x86::recycle_user_tag();
    cpu.user_cr3 = space.user_root | (cpu.pcid_mode ? (1ull << 63) | 1 : 0);
    asm volatile("mov %0, %%cr3" : : "r"(space.root) : "memory");
    cpu.user_space = &space;
    if (previous)
        previous->active_cpus.clear(cpu.id.value);
}

namespace {
bool entry_mapping(Space& space, uintptr_t begin, uintptr_t end, bool writable_page,
                   bool executable_page, bool shadow = false) {
    for (auto address = begin; address < end; address += 4096) {
        auto* entries = table(space.user_root);
        for (unsigned shift = 39; shift > 12; shift -= 9) {
            auto& entry = entries[(address >> shift) & 511];
            if (!entry) {
                const auto physical = new_table();
                if (!physical)
                    return false;
                entry = physical | present | writable;
            }
            entries = table(entry & address_mask);
        }
        memory::Mapping mapping;
        if (!memory::query({address}, mapping))
            return false;
        entries[(address >> 12) & 511] = (mapping.physical.value & address_mask) | present |
                                         (writable_page ? writable : 0) |
                                         (executable_page ? 0 : nx) | (shadow ? (1ull << 6) : 0);
    }
    return true;
}

bool build_entry_root(Space& space) {
    if (!entry_mapping(space, uintptr_t(entry_text_start), uintptr_t(entry_text_end), false,
                       true) ||
        !entry_mapping(space, uintptr_t(entry_data_start), uintptr_t(entry_data_end), true, false))
        return false;
    size_t directory_bytes;
    const auto directory = x86::cpu_directory(directory_bytes);
    if (directory_bytes &&
        !entry_mapping(space, directory, directory + directory_bytes, false, false))
        return false;
    for (unsigned i = 0; i < smp::online_count(); ++i) {
        auto& cpu = x86::cpu_at({i});
        const auto base = reinterpret_cast<uintptr_t>(&cpu);
        const auto descriptors = reinterpret_cast<uintptr_t>(&cpu.tss);
        if (!entry_mapping(space, base, base + 4096, true, false) ||
            !entry_mapping(space, descriptors, descriptors + 4096, true, false))
            return false;
        const uintptr_t shadow_tops[] = {cpu.entry_shadow_top, cpu.interrupt_ssp[1],
                                         cpu.interrupt_ssp[2], cpu.interrupt_ssp[3]};
        for (auto top : shadow_tops)
            if (!top || !entry_mapping(space, top + 8 - 16384, top + 8, false, false, true))
                return false;
        x86::EmergencyStack* stacks[] = {&cpu.entry, &cpu.emergency[0], &cpu.emergency[1],
                                         &cpu.emergency[2]};
        for (auto* stack : stacks) {
            const auto start = reinterpret_cast<uintptr_t>(stack->storage);
            if (!entry_mapping(space, start, start + x86::EmergencyStack::bytes, true, false))
                return false;
        }
    }
    return true;
}

// User-root supervisor leaves borrow permanent entry storage. Only their page
// tables are owned here; the lower half belongs to the full root.
void destroy_entry_tables(uint64_t physical, unsigned shift) {
    if (shift > 12) {
        const auto* entries = table(physical);
        for (unsigned i = shift == 39 ? 256 : 0; i < 512; ++i)
            if (entries[i] & present)
                destroy_entry_tables(entries[i] & address_mask, shift - 9);
    }
    memory::pages.release(physical);
}
}

void promote_background() {
    thp::background();
}

static Space* allocate_space(bool fresh) {
    auto* storage = memory::allocate(sizeof(Space), alignof(Space));
    if (!storage)
        return nullptr;
    auto* space = new (storage) Space;
    if (!space->active_cpus.configure(smp::online_count())) {
        space->~Space();
        memory::deallocate(space);
        return nullptr;
    }
    if (fresh)
        space->layout.initialize();
    space->root = new_table();
    if (!space->root) {
        space->~Space();
        memory::deallocate(space);
        return nullptr;
    }
    space->user_root = new_table();
    if (!space->user_root || !build_entry_root(*space)) {
        if (space->user_root)
            destroy_entry_tables(space->user_root, 39);
        memory::pages.release(space->root);
        space->~Space();
        memory::deallocate(space);
        return nullptr;
    }
    auto* destination = table(space->root);
    const auto* source = table(memory::kernel_root());
    for (unsigned i = 256; i < 512; ++i)
        destination[i] = source[i];
    return space;
}

Space* create_space() {
    return allocate_space(true);
}

namespace {
struct AttachedShared {
    ObjectNode index;
    SharedAttachment value;
};

void publish_attachment(Space& space, AttachedShared& entry) {
    const auto& value = entry.value;
    if (!space.attachments.insert(entry.index, value.address + value.bytes, &entry))
        debug::panic("shared-vm", "duplicate shared attachment extent");
    value.retain(value.context);
}

void retire_attachment(Space& space, AttachedShared& entry) {
    if (!space.attachments.remove(entry.index))
        debug::panic("shared-vm", "missing shared attachment extent");
    entry.value.release(entry.value.context);
    memory::deallocate(&entry);
}

bool clone_attachments(Space& child, const Space& parent) {
    for (auto* node = parent.attachments.lower_bound(0); node;
         node = parent.attachments.lower_bound(node->key + 1)) {
        auto* storage = metadata(sizeof(AttachedShared));
        if (!storage)
            return false;
        const auto& original = *static_cast<AttachedShared*>(node->object);
        auto& copy = *new (storage) AttachedShared{{}, original.value};
        publish_attachment(child, copy);
    }
    return true;
}

/** Indexed by end so this scan starts at the first possible overlap. */
bool splits_attachment(const Space& space, uintptr_t begin, uintptr_t end) {
    for (auto* node = space.attachments.lower_bound(begin + 1); node;
         node = space.attachments.lower_bound(node->key + 1)) {
        const auto& value = static_cast<AttachedShared*>(node->object)->value;
        if (value.address >= end)
            break;
        if (value.address < begin || node->key > end)
            return true;
    }
    return false;
}
}

static Space* fork_space_attempt(Space& parent, uintptr_t inherited_shadow, SharedObject*& retry,
                                 Backing*& file_retry, owned::Ref& waiting) {
    auto* child = allocate_space(false);
    if (!child)
        return nullptr;
    child->assign_budget(parent.budget());
    bool ok;
    {
        Guard guard(parent, false, false, SpaceWait::publication);
        // Reverse-map records expose the child to snapshot readers before it
        // can run. Keep its topology closed until its tables are complete.
        Guard child_guard(*child, false, true);
        // Sink frames are already covered by the inherited charge. A fork
        // pays for at most two, independent of retired connection history.
        bool sinks = true;
        for (unsigned i = 0; i < 2; ++i)
            if (parent.stream_sink[i] && !(child->stream_sink[i] = new_table()))
                sinks = false;
        child->thp_disabled = parent.thp_disabled;
        ok = sinks && service_charge(*child, parent.service_bytes, true) &&
             clone_regions(*child, parent, retry, file_retry, inherited_shadow) &&
             clone_table(*child, parent, parent.root, 39, 0, waiting);
        // This also completes partial write-protection when preparation fails.
        // The child cannot run before the parent's writable TLB entries drain.
        smp::shootdown(nullptr, 0, true, &parent.active_cpus);
        child->layout = parent.layout;
        child->image_code_only = parent.image_code_only;
        child->restricted_code = parent.restricted_code;
        child->abi = parent.abi;
        child->linux_program = parent.linux_program;
        child->program_break = parent.program_break;
        child->linux_auxv = parent.linux_auxv;
        child->linux_auxv_bytes = parent.linux_auxv_bytes;
        child->jit_disabled = parent.jit_disabled;
        child->checked_copy = parent.checked_copy;
        child->clock_page = parent.clock_page;
        child->main_stack_top = parent.main_stack_top;
        child->main_stack_low = parent.main_stack_low;
        if (ok)
            ok = clone_attachments(*child, parent);
    }
    if (!ok) {
        release_space(*child);
        return nullptr;
    }
    return child;
}

namespace {
void wait_resize(SharedObject& object) {
    object.resize_queue.wait(
        [](void* pointer) {
            return !__atomic_load_n(&static_cast<SharedObject*>(pointer)->resizing,
                                    __ATOMIC_ACQUIRE);
        },
        &object);
}
}

Space* fork_space(Space& parent, uintptr_t inherited_shadow) {
    for (;;) {
        SharedObject* retry = nullptr;
        Backing* file_retry = nullptr;
        owned::Ref waiting;
        auto* child = fork_space_attempt(parent, inherited_shadow, retry, file_retry, waiting);
        if (waiting) {
            owned::wait(*waiting);
            continue;
        }
        if (file_retry) {
            wait_cache_mapping(*file_retry->page_cache);
            release_backing(*file_retry);
            continue;
        }
        if (!retry)
            return child;
        wait_resize(*retry);
        release_shared(*retry);
    }
}

void retain_space(Space& space) {
    __atomic_add_fetch(&space.references, 1u, __ATOMIC_RELAXED);
}

bool share_process_space(Space& space) {
    Guard guard(space);
    if (space.live_service_mappings || space.draft_bytes)
        return false;
    // Publication cannot race the exclusive-owner check in activate_service_mapping.
    // Inactive reservations stay inactive while more than one process owns VM.
    retain_space(space);
    __atomic_add_fetch(&space.process_owners, 1u, __ATOMIC_ACQ_REL);
    return true;
}

void release_space(Space& space) {
    if (__atomic_sub_fetch(&space.references, 1u, __ATOMIC_ACQ_REL))
        return;
    if (space.active_cpus.any())
        debug::panic("user-vm", "reclaiming active root");
    // The final decrement forbids new snapshot pins. Unlink while the space
    // storage still exists; readers holding the object lock can safely fail CAS.
    for (auto* region = space.regions.lower_bound(bottom); region;
         region = space.regions.lower_bound(region->end))
        retire_mapping(*region);
    thp::cancel(space);
    destroy_entry_tables(space.user_root, 39);
    pmd::retire(space);
    destroy_table(space, space.root, 39);
    while (auto* region = space.regions.lower_bound(bottom)) {
        space.regions.remove(region->begin);
        release_region(region);
    }
    for (auto frame : space.stream_sink)
        if (frame)
            memory::pages.release(frame);
    service_uncharge(space, space.service_bytes);
    while (auto* node = space.attachments.lower_bound(0))
        retire_attachment(space, *static_cast<AttachedShared*>(node->object));
    cap_profile::release_remote(space.remote_session);
    cap_profile::release(space.cap_generation);
    workload::release_memory(space.budget(), space.table_bytes, workload::wired, 0);
    workload::release_controller(space.budget());
    space.~Space();
    memory::deallocate(&space);
}

static uintptr_t reserve_borrowed(Space& space, uint64_t physical, size_t bytes,
                                  memory::Cache cache, void* owner, RegionKind kind,
                                  bool resident_ram = true, const uint64_t* frames = nullptr,
                                  bool stream_sink = false) {
    if (!owner || !bytes || (bytes & 4095) ||
        (cache != memory::Cache::write_back && cache != memory::Cache::uncached &&
         (cache != memory::Cache::write_combining || resident_ram)))
        return 0;
    if (frames) {
        for (size_t i = 0; i < bytes / memory::page_size; ++i)
            if (!frames[i] || (frames[i] & ~address_mask))
                return 0;
    } else if (!physical || (physical & ~address_mask) ||
               bytes - memory::page_size > address_mask - physical) {
        return 0;
    }
    Guard guard(space);
    const auto address = space.regions.find_gap(bottom, top, bytes);
    if (!address) {
        return 0;
    }
    auto* region = new_region(address, address + bytes, 0);
    if (!region) {
        return 0;
    }
    const bool service = kind == RegionKind::service;
    if (service && !service_charge(space, bytes)) {
        release_region(region);
        return 0;
    }
    for (size_t offset = 0; offset < bytes; offset += 4096) {
        auto* entry = leaf(space, address + offset, true);
        if (!entry || *entry) {
            release_region(region);
            if (service)
                service_uncharge(space, bytes);
            return 0; // Prepared empty ancestors stay owned by the address space.
        }
    }
    region->kind = kind;
    region->backing->device_owner = owner;
    region->backing->device_physical = physical;
    region->backing->device_frames = frames;
    region->backing->device_cache = cache;
    region->backing->device_ram = resident_ram;
    region->backing->stream_sink = stream_sink;
    insert_region(space, *region);
    if (service)
        ++space.service_reservations;
    ++space.generation;
    return address;
}

static bool activate_borrowed(Space& space, uintptr_t address, void* owner, RegionKind kind,
                              unsigned permissions, bool user_buffer = false) {
    Guard guard(space);
    auto* region = space.regions.find(address);
    if (!owner || !region || region->begin != address || region->kind != kind ||
        region->backing->device_owner != owner || region->permissions ||
        (kind == RegionKind::service && region->backing->service_retired)) {
        return false;
    }
    if (kind == RegionKind::service &&
        (__atomic_load_n(&space.process_owners, __ATOMIC_ACQUIRE) != 1 || !(permissions & read) ||
         (permissions & ~(read | write))))
        return false;
    if (user_buffer) {
        auto& b = *region->backing;
        // Fork's discard policy is independent of checked copies through
        // the live owner. Closed regions never inherit service_buffer.
        if (kind != RegionKind::service || !b.device_frames || !b.device_ram)
            return false;
        b.service_buffer = true;
    }
    // IA32_PAT indices 0, 1, 3 are installed before each CPU goes online.
    const auto type = region->backing->device_cache;
    const auto cache = type == memory::Cache::uncached          ? 0x18u
                       : type == memory::Cache::write_combining ? 0x08u
                                                                : 0;
    for (auto cursor = address; cursor < region->end; cursor += 4096) {
        auto* entry = leaf(space, cursor);
        if (!entry || *entry) {
            debug::panic("user-vm", "reserved borrowed leaf changed");
        }
        const auto offset = cursor - address;
        const auto* frames = region->backing->device_frames;
        const auto physical =
            frames ? frames[offset / memory::page_size] : region->backing->device_physical + offset;
        const auto flags =
            present | user | borrowed | nx | cache | ((permissions & write) ? writable : 0);
        __atomic_store_n(entry, physical | flags, __ATOMIC_RELEASE);
        ++space.page_count;
        if (!region->backing->device_ram)
            ++space.mmio_pages;
    }
    region->permissions = permissions;
    if (kind == RegionKind::service)
        ++space.live_service_mappings;
    ++space.generation;
    return true;
}

static bool revoke_borrowed(Space& space, uintptr_t address, void* owner, RegionKind kind) {
    Guard guard(space);
    auto* region = space.regions.find(address);
    if (!owner || !region || region->begin != address || region->kind != kind ||
        region->backing->device_owner != owner) {
        return false;
    }
    // Close fault admission before invalidating; no fault can repopulate this region.
    if (kind == RegionKind::service && region->permissions && !region->backing->service_retired)
        --space.live_service_mappings;
    region->permissions = 0;
    constexpr size_t individual = 32; // Switch to one whole-space invalidation above this.
    uintptr_t addresses[individual];
    size_t count = 0;
    for (auto cursor = address; cursor < region->end; cursor += memory::page_size) {
        auto* entry = leaf(space, cursor);
        const auto old = __atomic_exchange_n(entry, uint64_t(0), __ATOMIC_ACQ_REL);
        if (!old)
            continue;
        if (!(old & borrowed))
            debug::panic("user-vm", "unowned leaf in borrowed reservation");
        if (count < individual)
            addresses[count] = cursor;
        ++count;
        --space.page_count;
        if (!region->backing->device_ram)
            --space.mmio_pages;
    }
    // The backing owner cannot release frames until this call returns, so all
    // leaves can be unpublished before issuing one synchronous shootdown.
    if (count > individual)
        smp::shootdown(nullptr, 0, true, &space.active_cpus);
    else if (count)
        smp::shootdown(addresses, count, false, &space.active_cpus);
    space.regions.remove(address);
    const auto bytes = region->end - region->begin;
    release_region(region);
    if (kind == RegionKind::service) {
        --space.service_reservations;
        service_uncharge(space, bytes);
    }
    ++space.generation;
    return true;
}

uintptr_t reserve_device(Space& space, uint64_t physical, size_t bytes, memory::Cache cache,
                         void* owner, bool resident_ram) {
    return reserve_borrowed(space, physical, bytes, cache, owner, RegionKind::device, resident_ram);
}

uintptr_t reserve_device_pages(Space& space, const uint64_t* frames, size_t count, void* owner) {
    if (!frames || count > SIZE_MAX / memory::page_size)
        return 0;
    return reserve_borrowed(space, 0, count * memory::page_size, memory::Cache::write_back, owner,
                            RegionKind::device, true, frames);
}

bool activate_device(Space& space, uintptr_t address, void* owner, bool writable) {
    return activate_borrowed(space, address, owner, RegionKind::device,
                             writable ? read | write : read);
}

bool revoke_device(Space& space, uintptr_t address, void* owner) {
    return revoke_borrowed(space, address, owner, RegionKind::device);
}

uintptr_t reserve_service_mapping(Space& space, uint64_t physical, size_t bytes, void* owner) {
    return reserve_borrowed(space, physical, bytes, memory::Cache::write_back, owner,
                            RegionKind::service);
}

uintptr_t reserve_service_pages(Space& space, const uint64_t* frames, size_t count, void* owner) {
    if (!frames || count > SIZE_MAX / memory::page_size)
        return 0;
    return reserve_borrowed(space, 0, count * memory::page_size, memory::Cache::write_back, owner,
                            RegionKind::service, true, frames);
}

size_t service_mapping_pages() {
    return __atomic_load_n(&charged_service_pages, __ATOMIC_RELAXED);
}

bool activate_service_mapping(Space& space, uintptr_t address, void* owner, unsigned permissions) {
    return activate_borrowed(space, address, owner, RegionKind::service, permissions);
}

bool activate_service_buffer(Space& space, uintptr_t address, void* owner) {
    return activate_borrowed(space, address, owner, RegionKind::service, read | write, true);
}

bool retire_service_mapping(Space& space, uintptr_t address, void* owner, uint64_t inert_physical) {
    Guard guard(space);
    auto* region = space.regions.find(address);
    if (!region || region->begin != address || region->kind != RegionKind::service ||
        region->backing->device_owner != owner || !region->permissions ||
        region->backing->service_retired || !inert_physical || (inert_physical & 4095))
        return false;

    const auto bytes = region->end - address;
    const auto old_physical = region->backing->device_physical;
    if (inert_physical > address_mask ||
        bytes - memory::page_size > address_mask - inert_physical ||
        (!region->backing->device_frames && inert_physical < old_physical + bytes &&
         old_physical < inert_physical + bytes))
        return false;

    if (const auto* frames = region->backing->device_frames) {
        for (size_t i = 0; i < bytes / memory::page_size; ++i)
            if (frames[i] >= inert_physical && frames[i] - inert_physical < bytes)
                return false;
    }

    // The owner prepares the entire inert ring before this call, including a
    // permanent closed status. During replacement a racing reader can observe
    // either backing, so neither may receive further service replies. This is
    // withdrawal of authority, not cancellation/replay of an uncertain request.
    const auto flags =
        present | user | borrowed | nx | ((region->permissions & write) ? writable : 0);
    for (auto cursor = address; cursor < region->end; cursor += 4096) {
        auto* entry = leaf(space, cursor);
        if (!entry || !(*entry & borrowed))
            debug::panic("user-vm", "lost live terminal mapping");
        __atomic_store_n(entry, (inert_physical + cursor - address) | flags, __ATOMIC_RELEASE);
    }
    region->backing->device_frames = nullptr;
    region->backing->device_physical = inert_physical;
    region->backing->service_retired = true;
    --space.live_service_mappings;
    ++space.generation;
    smp::shootdown(nullptr, 0, true, &space.active_cpus);
    return true;
}

static bool prepare_closed_pages(Space& space, Backing& backing) {
    if (backing.service_closed)
        return true;
    const auto count = backing.bytes / 4096;
    auto* frames = static_cast<uint64_t*>(metadata(count * sizeof(uint64_t)));
    if (!frames)
        return false;
    for (size_t i = 0; i < count; ++i) {
        frames[i] = new_frame(space.budget(), workload::wired | workload::ipc);
        if (!frames[i]) {
            while (i)
                release_frame(frames[--i]);
            memory::deallocate(frames);
            return false;
        }
    }
    backing.service_closed = frames;
    return true;
}

bool prepare_stream_close(Space& space) {
    Guard guard(space);
    for (auto& frame : space.stream_sink) {
        if (frame)
            continue;
        if (!service_charge(space, memory::page_size))
            return false;
        frame = new_table(); // Zero-filled ordinary RAM, owned by this address space.
        if (!frame) {
            service_uncharge(space, memory::page_size);
            return false;
        }
    }
    return true;
}

uintptr_t reserve_stream_pages(Space& space, const uint64_t* frames, size_t count, void* owner) {
    if (!frames || count > SIZE_MAX / memory::page_size)
        return 0;
    return reserve_borrowed(space, 0, count * memory::page_size, memory::Cache::write_back, owner,
                            RegionKind::service, true, frames, true);
}

uintptr_t reserve_stream_window(Space& space, uint64_t physical, size_t bytes, memory::Cache cache,
                                void* owner) {
    return reserve_borrowed(space, physical, bytes, cache, owner, RegionKind::service, false,
                            nullptr, true);
}

bool close_stream_mappings(Space& space, const uintptr_t* bases, size_t count, void* owner) {
    Guard guard(space);
    if (!owner || !space.stream_sink[0] || !space.stream_sink[1])
        return false;
    for (size_t i = 0; i < count; ++i) {
        const auto* region = space.regions.find(bases[i]);
        if (!region || region->begin != bases[i] || region->kind != RegionKind::service ||
            region->backing->device_owner != owner || !region->permissions ||
            !region->backing->stream_sink || region->backing->service_retired)
            return false;
    }

    size_t prepaid = history_charge(space);
    for (size_t i = 0; i < count; ++i) {
        auto* region = space.regions.find(bases[i]);
        // The immutable control view must always read as closed. Never alias
        // it to a writable discard frame, even for both ends in one process.
        const bool writes = region->permissions & write;
        const auto replacement =
            space.stream_sink[writes] | present | borrowed | user | nx | (writes ? writable : 0);
        for (auto cursor = region->begin; cursor < region->end; cursor += memory::page_size) {
            auto* entry = leaf(space, cursor);
            if (!entry || !(*entry & borrowed))
                debug::panic("user-vm", "lost direct stream leaf");
            __atomic_store_n(entry, replacement, __ATOMIC_RELEASE);
        }
        region->backing->device_owner = nullptr;
        region->backing->device_frames = nullptr;
        region->backing->device_physical = 0;
        region->backing->service_retired = true;
        --space.live_service_mappings;
        const auto pages = (region->end - region->begin) / memory::page_size;
        if (!region->backing->device_ram) {
            space.mmio_pages -= pages;
            region->backing->device_ram = true;
            region->backing->device_cache = memory::Cache::write_back;
        }
        space.stream_aliases[writes] += pages;
        prepaid += region->end - region->begin;
        compact_stream(space, *region);
    }
    ++space.generation;
    // A binding can cover several data extents, but none of its frames
    // return to the allocator until this one invalidation is acknowledged.
    smp::shootdown(nullptr, 0, true, &space.active_cpus);
    service_uncharge(space, prepaid - history_charge(space));
    return true;
}

bool prepare_service_mapping_close(Space& space, uintptr_t address, void* owner) {
    Guard guard(space);
    auto* region = space.regions.find(address);
    return owner && region && region->begin == address && region->kind == RegionKind::service &&
           region->backing->device_owner == owner && !region->backing->service_retired &&
           prepare_closed_pages(space, *region->backing);
}

bool close_service_mapping(Space& space, uintptr_t address, void* owner) {
    Guard guard(space);
    auto* region = space.regions.find(address);
    if (!owner || !region || region->begin != address || region->kind != RegionKind::service ||
        region->backing->device_owner != owner || !region->permissions ||
        region->backing->service_retired)
        return false;

    // Private callers may prepare here. Exposed aliases prepay before
    // publication, so coordinated withdrawal never needs to allocate.
    if (!prepare_closed_pages(space, *region->backing))
        return false;
    auto* closed = region->backing->service_closed;
    const auto pages = (region->end - address) / 4096;
    for (size_t i = 0; i < pages; ++i) {
        auto* entry = leaf(space, address + i * 4096);
        if (!entry || !(*entry & borrowed))
            debug::panic("user-vm", "lost service leaf during close");
        const auto flags = present | user | nx | ((*entry) & writable);
        if (!map_frame(closed[i], space, address + i * 4096, *region))
            debug::panic("user-vm", "fresh closed frame lost inline alias");
        __atomic_store_n(entry, closed[i] | flags, __ATOMIC_RELEASE);
    }
    // Prepared frame ownership has transferred to the PTEs. The metadata array
    // can disappear now; the pages remain until this VM's final destruction.
    region->backing->service_closed = nullptr;
    memory::deallocate(closed);
    region->backing->device_owner = nullptr;
    region->backing->device_frames = nullptr;
    region->backing->device_physical = 0;
    region->backing->service_retired = true;
    --space.live_service_mappings;
    ++space.generation;
    smp::shootdown(nullptr, 0, true, &space.active_cpus);
    return true;
}

bool revoke_service_mapping(Space& space, uintptr_t address, void* owner) {
    return revoke_borrowed(space, address, owner, RegionKind::service);
}

bool map_image(Space& space, uintptr_t address, size_t bytes, unsigned permissions,
               const vfs::Image& image, size_t file_offset, size_t file_bytes, size_t page_offset,
               const char* guest_name) {
    if (!image.size() || file_offset > image.size() || file_bytes > image.size() - file_offset ||
        !page_range(address, bytes) || !permissions_valid(permissions) || page_offset > bytes ||
        file_bytes > bytes - page_offset)
        return false;
    auto* region = new_region(address, address + bytes, permissions);
    if (!region)
        return false;
    auto& backing = *region->backing;
    backing.image = image;
    backing.guest_name = guest_name;
    if (space.admitted_code_only())
        backing.image_allowed = permissions;
    backing.page_cache = image.page_cache();
    backing.image_offset = file_offset;
    backing.data = image.data() ? image.data() + file_offset : nullptr;
    backing.file_bytes = file_bytes;
    backing.page_offset = page_offset;
    for (;;) {
        bool retry = false;
        {
            Guard guard(space);
            if (space.regions.first_overlap(address, address + bytes)) {
                release_region(region);
                return false;
            }
            if (prepare_cache_mapping(*region, backing.page_cache, space, &retry)) {
                insert_region(space, *region);
                ++space.generation;
                return true;
            }
        }
        if (!retry) {
            release_region(region);
            return false;
        }
        wait_cache_mapping(*backing.page_cache);
    }
}

static bool unmap_locked(Space&, uintptr_t, size_t, bool);

namespace {
// The topology writer excludes new pins. A waiter owns its original
// virtual identity even after COW, so neither discard nor replacement may
// silently reuse that address for unrelated storage while it is subscribed.
bool has_residency_pin(Space& space, uintptr_t begin, uintptr_t end) {
    LockedIrq lock(space.resident_pin_lock);
    const auto* pin = space.resident_pins.lower_bound(begin);
    return pin && pin->key < end;
}

// Ordinary user mappings can be replaced. A fixed address conveys no
// authority over an admitted image, service channel, hardware or CET stack.
bool replaceable(const Space& space, uintptr_t begin, uintptr_t end) {
    if (auto* node = space.attachments.lower_bound(begin + 1))
        if (static_cast<AttachedShared*>(node->object)->value.address < end)
            return false;
    for (auto* r = space.regions.first_overlap(begin, end); r && r->begin < end;
         r = space.regions.lower_bound(r->end)) {
        if (r->kind != RegionKind::ordinary || r->lock_publication || r->code != CodeState::none)
            return false;
        const auto& b = *r->backing;
        if (!b.anonymous && !b.file_source && !b.shared)
            return false;
    }
    return true;
}

long choose_mapping(Space& space, uintptr_t hint, size_t bytes, unsigned mode,
                    Arena arena = Arena::mapping) {
    if (!mode) {
        auto address = find_mapping(space, hint, bytes, arena);
        return address ? long(address) : -TU_ENOMEM;
    }
    if (!page_range(hint, bytes))
        return -TU_EINVAL;
    if (space.regions.first_overlap(hint, hint + bytes)) {
        if (mode & TU_MAP_FIXED_NOREPLACE)
            return -TU_EEXIST;
        if (!replaceable(space, hint, hint + bytes))
            return -TU_EPERM;
        if (has_residency_pin(space, hint, hint + bytes))
            return -TU_EBUSY;
        // A future-locked mapping can still fail during population after
        // publication. Avoid committing a destructive edit in that case.
        if (space.future_memory_lock)
            return -TU_EAGAIN;
    }
    return long(hint);
}

// Called with the same topology writer that chose the address, after
// admitting *all* new backing/membership and before infallible insertion.
long reserve_mapping(Space& space, Region& region, FutureMapping& publication, unsigned mode) {
    if (mode && space.regions.first_overlap(region.begin, region.end) &&
        !unmap_locked(space, region.begin, region.end - region.begin, false))
        return -TU_ENOMEM;
    return publication.reserve(region) ? 0 : -TU_EAGAIN;
}
}

long map_image_view(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                    const vfs::Image& image, uint64_t offset, unsigned mode) {
    if (!bytes || bytes > top - bottom - 4095 || (offset & 4095) || offset >= image.size())
        return -TU_EINVAL;
    // A metadata view is not an alternate executable/writable admission path.
    if (permissions != read)
        return -TU_EACCES;
    bytes = (bytes + 4095) & ~size_t(4095);
    if (bytes > ((image.size() - offset + 4095) & ~size_t(4095)))
        return -TU_EINVAL;
    const auto source_bytes = image.size() - offset < bytes ? image.size() - offset : bytes;
    auto* region = new_region(0, bytes, read);
    if (!region)
        return -TU_ENOMEM;
    region->backing->image = image;
    region->backing->image_offset = offset;
    region->backing->page_cache = image.page_cache();
    region->backing->image_allowed = read;
    region->backing->file_bytes = source_bytes;
    FutureMapping publication(space);
    for (;;) {
        bool retry = false;
        uintptr_t mapped = 0;
        {
            Guard guard(space, false, false, SpaceWait::lock_policy);
            const auto chosen = choose_mapping(space, hint, bytes, mode);
            if (chosen < 0) {
                release_region(region);
                return chosen;
            }
            if (prepare_cache_mapping(*region, region->backing->page_cache, space, &retry)) {
                region->begin = chosen;
                region->end = chosen + bytes;
                if (auto error = reserve_mapping(space, *region, publication, mode)) {
                    release_region(region);
                    return error;
                }
                insert_region(space, *region);
                placed(space, *region, Arena::mapping, hint);
                ++space.generation;
                mapped = chosen;
            }
        }
        if (mapped)
            return publication.finish(long(mapped));
        if (!retry) {
            release_region(region);
            return -TU_ENOMEM;
        }
        wait_cache_mapping(*region->backing->page_cache);
    }
}

long map_library(Space& space, const vfs::Image& image, bool qualified, const char* name) {
    if (space.cap_generation)
        if (auto error = space.cap_generation->check(image))
            return error;
    using tunix::loader::Elf;
    using tunix::loader::Phdr;
    Elf header;
    OwnedArray<Phdr> headers;
    if (image.size() < sizeof(header))
        return -TU_ENOEXEC;
    if (auto error = image.read(0, &header, sizeof(header)))
        return error;
    if (!tunix::loader::image_header(header, image.size()))
        return -TU_ENOEXEC;
    if (!headers.allocate(header.phnum))
        return -TU_ENOMEM;
    if (auto error = image.read(header.phoff, headers.data, header.phnum * sizeof(Phdr)))
        return error;
    tunix::loader::ImageLayout layout;
    const auto read_image = [&](uint64_t at, void* out, size_t n) {
        return !image.read(at, out, n);
    };
    tunix::elf::X86Features features;
    if (!tunix::loader::image_layout(header, headers.data, image.size(), layout) ||
        !tunix::elf::x86_features(read_image, image.size(), header.phoff, header.phnum,
                                  sizeof(Phdr), features) ||
        (!features.shadow_stack() && !(qualified && space.abi == ExecutionAbi::linux_x86_64)) ||
        (space.abi == ExecutionAbi::linux_x86_64 &&
         (!tunix::loader::linux_isa(features.isa_needed, x86::xstate::userspace_features()) ||
          !tunix::loader::linux_object(header, headers.data, tunix::loader::LinuxUse::library,
                                       read_image))))
        return -TU_ENOEXEC;

    // Prepare every segment and gap before publication. There is no MAP_FIXED
    // replacement window or partial image visible to sibling threads on failure.
    auto* page_cache = image.page_cache();
    size_t load_segments = 0;
    for (const auto& segment : headers)
        if (segment.type == 1 && segment.memory_bytes)
            ++load_segments;
    // Every load region has at most one gap before it.
    OwnedArray<Region*> regions;
    if (!regions.allocate(load_segments * 2))
        return -TU_ENOMEM;
    unsigned count = 0;
    auto add = [&](uintptr_t begin, uintptr_t end, const Phdr* segment) {
        auto* r = new_region(begin, end,
                             segment ? read | ((segment->flags & 2) ? write : 0u) |
                                           ((segment->flags & 1) ? execute : 0u)
                                     : 0u);
        if (!r)
            return false;
        regions[count++] = r;
        if (segment) {
            r->backing->image = image;
            r->backing->guest_name = name;
            if (space.admitted_code_only())
                r->backing->image_allowed = r->permissions;
            r->backing->page_cache = page_cache;
            r->backing->image_offset = segment->file_bytes ? segment->offset : 0;
            r->backing->page_offset = segment->address - begin;
            r->backing->file_bytes = segment->file_bytes;
        }
        return true;
    };
    auto cancel = [&] {
        while (count)
            release_region(regions[--count]);
    };
    uintptr_t cursor = 0;
    for (;;) {
        const Phdr* next = nullptr;
        for (unsigned i = 0; i < header.phnum; ++i)
            if (headers[i].type == 1 && headers[i].memory_bytes && headers[i].address >= cursor &&
                (!next || headers[i].address < next->address))
                next = &headers[i];
        if (!next)
            break;
        const auto begin = next->address & ~uintptr_t(4095);
        const auto end = (next->address + next->memory_bytes + 4095) & ~uintptr_t(4095);
        if ((cursor < begin && !add(cursor, begin, nullptr)) || !add(begin, end, next)) {
            cancel();
            return -TU_ENOMEM;
        }
        cursor = end;
    }
    // A fresh DSO draw is independent of the main executable, interpreter
    // and mapping cursor. Reuse the normal loader alignment checks.
    uint64_t bits = 0;
    if (space.layout.seeded && !random::bytes(&bits, sizeof(bits))) {
        cancel();
        return -TU_EAGAIN;
    }
    const auto start = placement(Arena::library, bits);
    FutureMapping publication(space);
    for (;;) {
        bool retry = false;
        uintptr_t mapped = 0;
        {
            Guard guard(space, false, false, SpaceWait::lock_policy);
            auto base = space.regions.find_aligned_gap(start, top, layout.bytes, layout.alignment);
            if (!base)
                base = space.regions.find_aligned_gap(bottom, top, layout.bytes, layout.alignment);
            if (!base) {
                cancel();
                return -TU_ENOMEM;
            }
            bool ready = true;
            for (unsigned i = 0; i < count && ready; ++i)
                if (regions[i]->backing->page_cache)
                    ready = prepare_cache_mapping(*regions[i], page_cache, space, &retry);
            if (ready) {
                for (unsigned i = 0; i < count; ++i) {
                    regions[i]->begin += base;
                    regions[i]->end += base;
                }
                if (!publication.reserve(regions.data, count)) {
                    cancel();
                    return -TU_EAGAIN;
                }
                for (unsigned i = 0; i < count; ++i)
                    insert_region(space, *regions[i]);
                ++space.generation;
                __atomic_add_fetch(&image_metrics[0], uint64_t(1), __ATOMIC_RELAXED);
                mapped = base;
            } else {
                // Release prepared memberships before retrying outside topology.
                for (unsigned i = 0; i < count; ++i)
                    retire_mapping(*regions[i]);
            }
        }
        if (mapped)
            return publication.finish(long(mapped));
        if (!retry) {
            cancel();
            return -TU_ENOMEM;
        }
        wait_cache_mapping(*page_cache);
    }
}

uint64_t image_metric(unsigned index) {
    return index < 9 ? __atomic_load_n(&image_metrics[index], __ATOMIC_RELAXED) : 0;
}

bool map(Space& space, uintptr_t address, size_t bytes, unsigned permissions) {
    if (!page_range(address, bytes) || !permissions_valid(permissions))
        return false;
    Guard guard(space);
    return map_locked(space, address, bytes, permissions);
}

namespace {
SpinLock shared_budget_lock;
ObjectIndex shared_charges;
size_t shared_objects;
size_t shared_pages;

// Reserve logical wired extents before publication. Account object storage too
// so zero-length internal objects and tiny public objects still consume credit.
constexpr size_t wired_object_pages =
    (sizeof(SharedObject) + memory::page_size - 1) / memory::page_size;

size_t wired_limit(tuning::Key key) {
    const auto configured = tuning::get(key);
    if (configured)
        return configured;
    // Keep most RAM available for the VM pager, cache and applications.
    // Ordinary and signed callers share the same policy and per-UID budget.
    const auto managed = memory::pages.managed_pages();
    return managed / (key == tuning::wired_shm_system_limit ? 16 : 64);
}

bool wired_room(size_t pages, size_t used, tuning::Key key) {
    const auto maximum = wired_limit(key);
    return used <= maximum && pages <= maximum - used;
}

SharedCharge* charge_shared(uint32_t uid, size_t pages, long& error) {
    SharedCharge* candidate = nullptr;
    SharedCharge* result = nullptr;
    for (;;) {
        {
            LockedIrq guard(shared_budget_lock);
            error = -TU_ENFILE;
            if (!wired_room(pages, shared_pages, tuning::wired_shm_system_limit) ||
                !wired_room(pages, size_t(0), tuning::wired_shm_uid_limit))
                break;
            auto* node = shared_charges.find(uid);
            auto* charge = node ? static_cast<SharedCharge*>(node->object) : candidate;
            if (charge) {
                if (!wired_room(pages, charge->pages, tuning::wired_shm_uid_limit))
                    break;
                if (!node) {
                    if (!shared_charges.insert(charge->node, uid, charge))
                        debug::panic("shared-vm", "duplicate UID charge");
                    candidate = nullptr;
                }
                ++charge->objects;
                charge->pages += pages;
                ++shared_objects;
                shared_pages += pages;
                result = charge;
                break;
            }
        }
        // Recheck after fallible allocation. Another creator may have
        // installed the same UID while the accounting lock was released.
        if (auto* storage = metadata(sizeof(SharedCharge)))
            candidate = new (storage) SharedCharge{};
        else {
            error = -TU_ENOMEM;
            break;
        }
    }
    memory::deallocate(candidate);
    return result;
}

void uncharge_shared(SharedCharge& charge, size_t pages) {
    bool last;
    {
        LockedIrq guard(shared_budget_lock);
        if (!charge.objects || !shared_objects || pages > charge.pages || pages > shared_pages)
            debug::panic("shared-vm", "invalid wired reservation release");
        last = !--charge.objects;
        charge.pages -= pages;
        --shared_objects;
        shared_pages -= pages;
        if (last && !shared_charges.remove(charge.node))
            debug::panic("shared-vm", "missing UID charge");
    }
    if (last)
        memory::deallocate(&charge);
}

}

SharedCharge* reserve_wired_pages(uint32_t uid, size_t pages) {
    long error;
    return pages ? charge_shared(uid, pages, error) : nullptr;
}

void release_wired_pages(SharedCharge& charge, size_t pages) {
    uncharge_shared(charge, pages);
}

uint64_t wired_shared_usage(bool objects) {
    LockedIrq guard(shared_budget_lock);
    return objects ? shared_objects : shared_pages;
}

SharedObject* create_shared(size_t bytes, uint32_t uid, long& error, bool pageable, bool memfd) {
    error = -TU_EINVAL;
    if (bytes > INT64_MAX)
        return nullptr;
    const size_t pages = (bytes + 4095) / 4096 + wired_object_pages;
    SharedCharge* charge = nullptr;
    if (!pageable) {
        charge = charge_shared(uid, pages, error);
        if (!charge)
            return nullptr;
    }
    error = -TU_ENOMEM;
    auto* storage = metadata(sizeof(SharedObject), alignof(SharedObject));
    if (!storage) {
        if (charge)
            uncharge_shared(*charge, pages);
        return nullptr;
    }
    auto& object = *new (storage) SharedObject{};
    static uint64_t next_identity;
    object.identity = __atomic_add_fetch(&next_identity, 1, __ATOMIC_RELAXED);
    object.charge = charge;
    object.controller = workload::current_controller();
    workload::retain_controller(object.controller);
    object.bytes = bytes;
    object.pageable = pageable;
    object.memfd = memfd;
    error = 0;
    return &object;
}

void retain_shared(SharedObject& object) {
    __atomic_add_fetch(&object.references, 1u, __ATOMIC_RELAXED);
}

void release_shared(SharedObject& object) {
    if (__atomic_sub_fetch(&object.references, 1u, __ATOMIC_ACQ_REL))
        return;
    SharedPage* retired = nullptr;
    for (auto& domain : object.domains)
        domain.detach_from(0, retired);
    release_shared_pages(retired);
    if (object.charge)
        uncharge_shared(*object.charge, (object.bytes + 4095) / 4096 + wired_object_pages);
    workload::release_controller(object.controller);
    object.~SharedObject();
    memory::deallocate(&object);
}

size_t shared_size(const SharedObject& object) {
    return __atomic_load_n(&object.bytes, __ATOMIC_ACQUIRE);
}

size_t shared_pages_backed(const SharedObject& object) {
    size_t pages = 0;
    for (const auto& domain : object.domains)
        pages += __atomic_load_n(&domain.slots, __ATOMIC_RELAXED);
    return pages;
}

uint64_t shared_identity(const SharedObject& object) {
    return object.identity;
}

bool initialize_shared(SharedObject& object, const void* source, size_t bytes) {
    // Only before publication: no file, mapping or futex can reach this object.
    auto& domain = object.domain(0);
    if (!object.bytes || bytes > object.bytes || bytes > 4096 || domain.find(0))
        return false;
    auto* storage = metadata(sizeof(SharedPage));
    if (!storage)
        return false;
    const auto frame = new_frame(object.controller, workload::ipc);
    if (!frame) {
        memory::deallocate(storage);
        return false;
    }
    copy(table(frame), source, bytes);
    auto descriptor = owned::reference(frame);
    owned::shared(*descriptor, object.pageable);
    auto* slot = new (storage) SharedPage{};
    domain.insert(*slot, 0, *descriptor);
    release_frame(frame); // Drop creation ref; shared classification permits PFN retirement.
    return true;
}

namespace {
class ObjectTransaction {
    SharedObject& object_;

public:
    explicit ObjectTransaction(SharedObject& object) : object_(object) {
        if (!object_.resize_mutex.lock())
            debug::panic("shared-vm", "resize outside thread context");
    }

    ~ObjectTransaction() {
        object_.resize_mutex.unlock();
    }
};

class ExtentClosure {
    SharedObject& object_;
    SharedMappingSnapshot snapshot_;
    size_t blocked_ = 0;

public:
    explicit ExtentClosure(SharedObject& object) : object_(object) {
        LockedIrq guard(object_.seal_lock);
        __atomic_store_n(&object_.resizing, true, __ATOMIC_RELEASE);
    }

    ~ExtentClosure() {
        {
            LockedIrq guard(object_.seal_lock);
            __atomic_store_n(&object_.resizing, false, __ATOMIC_RELEASE);
        }
        object_.resize_queue.wake_all();
        for (size_t i = 0; i < blocked_; ++i) {
            auto& space = snapshot_[i];
            __atomic_sub_fetch(&space.resize_blocks, 1u, __ATOMIC_RELEASE);
            space.resize_queue.wake_all();
        }
    }

    bool prepare() {
        if (!snapshot_.capture(object_))
            return false;
        for (; blocked_ < snapshot_.count(); ++blocked_)
            __atomic_add_fetch(&snapshot_[blocked_].resize_blocks, 1u, __ATOMIC_ACQ_REL);
        return true;
    }

    size_t count() const {
        return snapshot_.count();
    }

    Space& space(size_t i) const {
        return snapshot_[i];
    }
};

// The extent closure excludes new topology/page accesses. Existing leases drain
// at this writer; only the resizer bypasses the admission barrier. Ring-3 users
// stop accessing removed frames when the targeted shootdown is acknowledged.
void invalidate_shared_extent(Space& space, SharedObject& object, size_t first, size_t end) {
#if TUNIX_SELF_TESTS
    __atomic_add_fetch(&resize_space_visits, uint64_t(1), __ATOMIC_RELAXED);
#endif
    Guard guard(space, false, true);
    for (auto* region = space.regions.lower_bound(bottom); region;
         region = space.regions.lower_bound(region->end)) {
        if (region->backing->shared != &object)
            continue;
        const size_t region_end = region->offset + region->end - region->begin;
        if (region->offset >= end || region_end <= first)
            continue;
        auto cursor = region->begin + (first > region->offset ? first - region->offset : 0);
        const auto limit = region->begin + (end < region_end ? end : region_end) - region->offset;
        pmd::split(space, cursor, limit);
        const auto changed = retire_leaves(space, cursor, limit);
#if TUNIX_SELF_TESTS
        if (changed) {
            __atomic_add_fetch(&resize_shootdowns, uint64_t(1), __ATOMIC_RELAXED);
            __atomic_add_fetch(&resize_leaf_removals, uint64_t(changed), __ATOMIC_RELAXED);
        }
#else
        (void)changed;
#endif
    }
}
}

static long resize_locked(SharedObject& object, size_t bytes, vfs::FileSizeLimit* limit) {
    if (bytes > INT64_MAX)
        return -TU_EFBIG;
    const size_t previous = shared_size(object);
    const auto seals = shared_seals(object);
    if ((!object.memfd && (seals & TU_SHM_SEAL_WRITE)) ||
        (bytes > previous && (seals & TU_SHM_SEAL_GROW)) ||
        (bytes < previous && (seals & TU_SHM_SEAL_SHRINK)))
        return -TU_EPERM;
    if (limit && !limit->allow_growth(previous, bytes))
        return -TU_EFBIG;
    if (previous == bytes)
        return 0;
    if (object.extent_generation == UINT64_MAX)
        return -TU_EOVERFLOW;
    const size_t pages = (bytes + 4095) / 4096;
    const size_t previous_pages = (previous + 4095) / 4096;
    if (object.pageable && bytes > previous && !(previous & 4095)) {
        // No boundary slack, wired quota, old PTE or futex can refer to
        // these new indices. Appending full pages needs no alias rendezvous.
        __atomic_add_fetch(&object.extent_generation, uint64_t(1), __ATOMIC_RELEASE);
        __atomic_store_n(&object.bytes, bytes, __ATOMIC_RELEASE);
        return 0;
    }
    ExtentClosure closure(object); // Close new slot publication before boundary capture.
    const size_t boundary = bytes < previous ? bytes : previous;
    owned::Ref boundary_page;
    owned::Pin boundary_pin;
    if ((boundary & 4095) && boundary / 4096 < previous_pages) {
        const auto index = boundary / 4096;
        auto& domain = object.domain(index);
        if (!domain.lock.lock())
            debug::panic("shared-vm", "resize without thread");
        if (auto* slot = domain.find(index)) {
            owned::retain(*slot->page);
            boundary_page = owned::Ref(slot->page);
        }
        domain.lock.unlock();
        while (boundary_page && !boundary_pin) {
            if (!vm::pager::restore(*boundary_page))
                return -TU_ENOMEM;
            boundary_pin = owned::Pin(*boundary_page);
            if (!boundary_pin)
                owned::wait(*boundary_page);
        }
    }
    if (!closure.prepare())
        return -TU_ENOMEM;
    // Growth reserves quota before the first destructive operation; shrink
    // returns quota only after the old extent has lost all accessible aliases.
    if (object.charge && pages > previous_pages) {
        bool charged = false;
        {
            LockedIrq budget(shared_budget_lock);
            auto& charge = *object.charge;
            const auto growth = pages - previous_pages;
            if (wired_room(growth, charge.pages, tuning::wired_shm_uid_limit) &&
                wired_room(growth, shared_pages, tuning::wired_shm_system_limit)) {
                charge.pages += growth;
                shared_pages += growth;
                charged = true;
            }
        }
        if (!charged)
            return -TU_ENOSPC;
    }
    // No fallible operation follows. Drain every captured space, even on aligned
    // growth with no resident pages to remove, before publishing the extent.
    const size_t first = boundary & ~size_t(4095);
    const size_t end = bytes < previous    ? previous_pages * 4096
                       : (previous & 4095) ? previous_pages * 4096
                                           : first;
    for (size_t i = 0; i < closure.count(); ++i)
        invalidate_shared_extent(closure.space(i), object, first, end);
    if (bytes < previous) {
        bool invalidated = false;
        {
            LockedIrq guard(object.seal_lock);
            for (auto* key = object.keys; key; key = key->next) {
                if (key->offset > bytes || (key->wide ? 8u : 4u) > bytes - key->offset)
                    invalidated |= !__atomic_exchange_n(&key->invalidated, true, __ATOMIC_ACQ_REL);
            }
        }
        if (invalidated)
            futex_wake_invalidated();
    }
    if (boundary_pin) {
        auto* tail = reinterpret_cast<uint8_t*>(table(boundary_pin.physical()));
        const auto valid = boundary % memory::page_size;
        __builtin_memset(tail + valid, 0, memory::page_size - valid);
    }
    SharedPage* retired = nullptr;
    if (pages < previous_pages) {
        // Closing publication and draining each enrolled topology excludes
        // lookups/installs here, including operation retries after DMA/copy.
        for (auto& domain : object.domains)
            domain.detach_from(pages, retired);
    }
    // Extent publication is the successful resize linearization point. Barriers
    // reopen only after retired ownership and accounting have been reconciled.
    __atomic_add_fetch(&object.extent_generation, uint64_t(1), __ATOMIC_RELEASE);
    __atomic_store_n(&object.bytes, bytes, __ATOMIC_RELEASE);
    release_shared_pages(retired);
    if (object.charge && pages < previous_pages) {
        LockedIrq budget(shared_budget_lock);
        object.charge->pages -= previous_pages - pages;
        shared_pages -= previous_pages - pages;
    }
    return 0;
}

long resize_shared(SharedObject& object, size_t bytes, vfs::FileSizeLimit* limit) {
    ObjectTransaction transaction(object);
    return resize_locked(object, bytes, limit);
}

#include "user_memfd.hpp"

unsigned shared_seals(const SharedObject& object) {
    return __atomic_load_n(&object.seals, __ATOMIC_ACQUIRE);
}

long seal_shared(SharedObject& object, unsigned seals) {
    const unsigned extra =
        TU_SHM_SEAL_GROW | TU_SHM_SEAL_SHRINK | TU_SHM_SEAL_FUTURE_WRITE | TU_SHM_SEAL_EXEC;
    if (seals & ~(TU_SHM_SEAL_WRITE | TU_SHM_SEAL_SEAL | (object.memfd ? extra : 0)))
        return -TU_EINVAL;
    ObjectTransaction transaction(object);
    LockedIrq guard(object.seal_lock);
    const unsigned previous = shared_seals(object);
    if (object.memfd && (previous & TU_SHM_SEAL_SEAL))
        return -TU_EPERM;
    if (!(seals & ~previous))
        return 0;
    if (previous & TU_SHM_SEAL_SEAL)
        return -TU_EPERM;
    if ((seals & TU_SHM_SEAL_WRITE) && object.writable_leases)
        return -TU_EBUSY;
    __atomic_store_n(&object.seals, previous | seals, __ATOMIC_RELEASE);
    return 0;
}

namespace {
/** Serialize a cache incarnation's revocation without holding its membership
 * spinlock over VM work. Existing space memberships may split/coalesce; new
 * spaces and image-fault publication wait for this epoch to finish. */
class CacheRevocation {
    cache::Object& object_;

public:
    explicit CacheRevocation(cache::Object& object) : object_(object) {
        if (!object_.mappings.gate.lock())
            debug::panic("cache-vm", "revocation outside thread context");
        LockedIrq lock(object_.mappings.lock);
        if (object_.mappings.generation == UINT64_MAX)
            debug::panic("cache-vm", "revocation epoch exhausted");
        ++object_.mappings.generation;
        __atomic_store_n(&object_.mappings.retiring, true, __ATOMIC_RELEASE);
    }

    ~CacheRevocation() {
        {
            LockedIrq lock(object_.mappings.lock);
            __atomic_store_n(&object_.mappings.retiring, false, __ATOMIC_RELEASE);
        }
        object_.mappings.changed.wake_all();
        object_.mappings.gate.unlock();
    }

    template <class Visit> long each_space(Visit visit) {
        uintptr_t cursor = 0;
        long error = 0;
        for (;;) {
            Space* spaces[32];
            unsigned count = 0;
            bool end = false;
            {
                LockedIrq lock(object_.mappings.lock);
                for (unsigned work = 0; work < 32; ++work) {
                    auto* node = object_.mappings.spaces.lower_bound(cursor);
                    if (!node) {
                        end = true;
                        break;
                    }
                    auto& membership = *static_cast<cache::MappedSpace*>(node->object);
                    const auto key = uintptr_t(node->key);
                    if (try_retain_mapped_space(*membership.space))
                        spaces[count++] = membership.space;
                    if (key == UINTPTR_MAX) {
                        end = true;
                        break;
                    }
                    cursor = key + 1;
                }
            }
            for (unsigned i = 0; i < count; ++i) {
                auto& space = *spaces[i];
                {
                    Guard topology(space);
                    cache::MappedSpace* membership = nullptr;
                    {
                        LockedIrq lock(object_.mappings.lock);
                        if (auto* node = object_.mappings.spaces.find(uintptr_t(&space)))
                            membership = static_cast<cache::MappedSpace*>(node->object);
                    }
                    // This space's topology writer keeps its list/link alive.
                    if (membership)
                        if (auto result = visit(space, membership->regions); result && !error)
                            error = result;
                }
                release_space(space); // May be the last pin; never under VM/cache locks.
            }
            if (end)
                return error;
        }
    }
};

// Translate a segment-relative VM page to its canonical file-cache page. A
// partial segment page is privately zero-padded and is never a cache alias.
bool cache_page_offset(const Region& region, uintptr_t address, uint64_t& offset) {
    offset = region.offset + address - region.begin;
    const auto& backing = *region.backing;
    if (!backing.image.size())
        return true;
    if (offset < backing.page_offset || offset - backing.page_offset > backing.file_bytes ||
        backing.file_bytes - (offset - backing.page_offset) < 4096)
        return false;
    offset = backing.image_offset + offset - backing.page_offset;
    return !(offset & 4095);
}

// Restrict each page-table walk to the requested file interval. A scalar cold
// candidate must not rescan every resident page of a large executable mapping.
bool cache_mapping_range(const Region& region, uint64_t first, uint64_t count, FileRevoke mode,
                         uintptr_t& begin, uintptr_t& end) {
    const auto& b = *region.backing;
    const auto bytes = region.end - region.begin;
    if (mode == FileRevoke::truncate) {
        if (first >= region.offset + bytes)
            return false;
        begin =
            region.begin + (first > region.offset ? (first - region.offset) & ~uint64_t(4095) : 0);
        end = region.end;
        return true;
    }
    uint64_t lo = region.offset, hi = region.offset + bytes;
    if (b.image.size()) {
        if ((b.image_offset & 4095) != (b.page_offset & 4095))
            return false;
        if (lo < b.page_offset)
            lo = b.page_offset;
        if (hi > b.page_offset + b.file_bytes)
            hi = b.page_offset + b.file_bytes;
        lo = (lo + 4095) & ~uint64_t(4095);
        hi &= ~uint64_t(4095);
    }
    if (lo >= hi)
        return false;
    const auto file = b.image.size() ? b.image_offset + lo - b.page_offset : lo;
    const auto page = file / 4096, limit = page + (hi - lo) / 4096;
    const auto wanted_end = count > UINT64_MAX - first ? UINT64_MAX : first + count;
    const auto lower = first > page ? first : page;
    const auto upper = wanted_end < limit ? wanted_end : limit;
    if (lower >= upper)
        return false;
    begin = region.begin + lo - region.offset + (lower - page) * 4096;
    end = begin + (upper - lower) * 4096;
    return true;
}

long revoke_cache_pages(CacheRevocation& transaction, uint64_t first, uint64_t count,
                        FileRevoke mode, bool age_images) {
    if (mode == FileRevoke::write_protect) {
        // No frame changes owner here. Invalidate once per address space,
        // across all aliases, before the filesystem can take its snapshot.
        return transaction.each_space([&](Space& space, Region* regions) -> long {
            Invalidation changed;
            for (auto* r = regions; r; r = r->mapping_next) {
                uintptr_t begin, end;
                // Only shared writers need to be rearmed. Read aliases
                // may keep their large translation across writeback.
                if (!r->backing->file_shared || !(r->permissions & write) ||
                    !cache_mapping_range(*r, first, count, mode, begin, end))
                    continue;
                pmd::split(space, begin, end);
                visit_leaves(space, begin, end, false, [&](auto at, auto* entry, auto value) {
                    if (value & writable) {
                        // Read-only + dirty is reserved for CET shadow stacks.
                        __atomic_fetch_and(entry, ~(writable | (1ull << 6)), __ATOMIC_RELEASE);
                        changed.add(at);
                    }
                });
            }
            changed.complete(space);
            return 0;
        });
    }
    const bool reclaim = mode == FileRevoke::reclaim;
    const bool remove_cached = reclaim || mode == FileRevoke::invalidate;
    if (remove_cached) {
        const bool enabled = tuning::get(tuning::image_reclaim);
        const bool age = reclaim && age_images && tuning::get(tuning::image_reclaim_age);
        // Inspect all aliases before evicting any. One hot image mapping earns
        // the entire canonical page another pass; private COW bytes are skipped.
        const auto error = transaction.each_space([&](Space& space, Region* regions) -> long {
            long result = 0;
            bool changed = false;
            for (auto* r = regions; r; r = r->mapping_next) {
                uintptr_t begin, end;
                if (!cache_mapping_range(*r, first, count, mode, begin, end))
                    continue;
                pmd::split(space, begin, end);
                for (auto at = next_resident(space.root, 39, 0, begin, end); at < end;
                     at = next_resident(space.root, 39, 0, at + 4096, end)) {
                    uint64_t offset;
                    if (!cache_page_offset(*r, at, offset) || offset / 4096 < first ||
                        offset / 4096 - first >= count)
                        continue;
                    auto* entry = leaf(space, at);
                    if (!cached_frame(*entry & address_mask))
                        continue;
                    if ((reclaim && r->memory_lock != MemoryLock::unlocked) ||
                        temporarily_pinned_frame(*entry & address_mask))
                        result = -TU_EBUSY;
                    if (!r->backing->image.size())
                        continue;
                    __atomic_add_fetch(&image_metrics[7], uint64_t(1), __ATOMIC_RELAXED);
                    if (!enabled)
                        result = -TU_EBUSY;
                    else if (age && (*entry & accessed)) {
                        *entry &= ~accessed;
                        changed = true;
                        if (!result)
                            result = -TU_EAGAIN;
                        __atomic_add_fetch(&image_metrics[6], uint64_t(1), __ATOMIC_RELAXED);
                    }
                }
            }
            if (changed)
                smp::shootdown(nullptr, 0, true, &space.active_cpus);
            return result;
        });
        if (error)
            return error;
    }

    // A partial private EOF page can be compressed. Retain prepared boundary
    // pins across retries; never restore while holding the topology writer.
    struct Boundary {
        owned::Ref page;
        owned::Pin pin;
        Boundary* next = nullptr;
    };

    struct Boundaries {
        Boundary* head = nullptr;

        ~Boundaries() {
            while (head) {
                auto* node = head;
                head = node->next;
                node->~Boundary();
                memory::deallocate(node);
            }
        }
    } boundaries;

    for (;;) {
        owned::Ref pending;
        auto result = transaction.each_space([&](Space& space, Region* regions) -> long {
            long error = 0;
            uint64_t retired[cache::io_pages];
            uintptr_t retired_addresses[cache::io_pages];
            unsigned changed = 0, retained = 0;
            auto complete = [&] {
                if (!changed)
                    return;
                // Removed frames stay pinned until every CPU acknowledges the PTE
                // batch. Shared-write protection retains its ordinary mapping pins.
                smp::shootdown(nullptr, 0, true, &space.active_cpus);
                unsigned resident_count = 0;
                for (unsigned j = 0; j < retained; ++j) {
                    if (auto* page = owned::entry_page(retired[j])) {
                        owned::unmap(*page, space, retired_addresses[j]);
                        owned::release(*page);
                        __atomic_sub_fetch(&space.paged_count, size_t(1), __ATOMIC_RELAXED);
                    } else {
                        unmap_frame(retired[j] & address_mask, space, retired_addresses[j]);
                        ++resident_count;
                    }
                }
                if (resident_count)
                    __atomic_sub_fetch(&space.page_count, size_t(resident_count), __ATOMIC_RELAXED);
                changed = retained = 0;
            };
            for (auto* r = regions; r; r = r->mapping_next) {
                const bool image = r->backing->image.size() != 0;
                if (image && !remove_cached) {
                    if (mode == FileRevoke::truncate)
                        error = -TU_EBUSY;
                    continue;
                }
                uintptr_t begin, end;
                if (!cache_mapping_range(*r, first, count, mode, begin, end))
                    continue;
                pmd::split(space, begin, end);
                for (auto at =
                         next_resident(space.root, 39, 0, begin, end, mode == FileRevoke::truncate);
                     at < end; at = next_resident(space.root, 39, 0, at + 4096, end,
                                                  mode == FileRevoke::truncate)) {
                    uint64_t offset;
                    if (!cache_page_offset(*r, at, offset))
                        continue;
                    if (mode == FileRevoke::truncate) {
                        if (offset + 4096 <= first)
                            continue;
                        if (offset < first) {
                            auto* entry = leaf(space, at);
                            if (auto* page = owned::entry_page(*entry)) {
                                Boundary* prepared = boundaries.head;
                                while (prepared && prepared->page.get() != page)
                                    prepared = prepared->next;
                                if (!prepared) {
                                    if (!pending) {
                                        owned::retain(*page);
                                        pending = owned::Ref(page);
                                    }
                                    continue;
                                }
                                *entry = prepared->pin.physical() |
                                         (r->permissions ? present : inactive) | user | accessed |
                                         (uint64_t(r->protection_key) << 59) |
                                         ((r->permissions & write) ? cow : 0) | nx;
                                __atomic_add_fetch(&space.page_count, size_t(1), __ATOMIC_RELAXED);
                                __atomic_sub_fetch(&space.paged_count, size_t(1), __ATOMIC_RELAXED);
                            }
                            // Preserve private COW bytes before zeroing the EOF tail.
                            if (!r->backing->file_shared && !cached_frame(*entry & address_mask)) {
                                if (!exclusive_frame(*entry & address_mask)) {
                                    const auto replacement = new_frame(space.budget());
                                    if (!replacement) {
                                        error = -TU_ENOMEM;
                                        continue;
                                    }
                                    if (!map_frame(replacement, space, at, *r)) {
                                        release_frame(replacement);
                                        error = -TU_ENOMEM;
                                        continue;
                                    }
                                    const auto old = *entry & address_mask;
                                    copy(table(replacement), table(old), 4096);
                                    *entry = replacement | (*entry & ~address_mask);
                                    smp::shootdown(nullptr, 0, true, &space.active_cpus);
                                    unmap_frame(old, space, at);
                                }
                                auto* data =
                                    reinterpret_cast<uint8_t*>(table(*entry & address_mask));
                                const auto valid = first - offset;
                                __builtin_memset(data + valid, 0, memory::page_size - valid);
                            }
                            continue;
                        }
                    } else if (offset / 4096 < first || offset / 4096 - first >= count)
                        continue;
                    auto* entry = leaf(space, at);
                    const auto value = *entry;
                    const auto physical = value & address_mask;
                    const bool paged = owned::entry_page(value) != nullptr;
                    if (mode != FileRevoke::truncate && !cached_frame(physical))
                        continue;
                    if ((reclaim && r->memory_lock != MemoryLock::unlocked) ||
                        (!paged && temporarily_pinned_frame(physical))) {
                        error = -TU_EBUSY;
                        continue;
                    }
                    *entry = image ? image_evicted : 0;
                    if (image)
                        __atomic_add_fetch(&image_metrics[4], uint64_t(1), __ATOMIC_RELAXED);
                    retired_addresses[retained] = at;
                    retired[retained++] = value;
                    if (++changed == cache::io_pages)
                        complete();
                }
            }
            complete();
            return error;
        });
        if (result || !pending)
            return result;
        auto* storage = memory::allocate(sizeof(Boundary), alignof(Boundary));
        if (!storage)
            return -TU_ENOMEM;
        auto* node = new (storage) Boundary;
        node->page = static_cast<owned::Ref&&>(pending);
        while (!node->pin) {
            if (!vm::pager::restore(*node->page)) {
                node->~Boundary();
                memory::deallocate(node);
                return -TU_ENOMEM;
            }
            node->pin = owned::Pin(*node->page);
            if (!node->pin)
                owned::wait(*node->page);
        }
        node->next = boundaries.head;
        boundaries.head = node;
    }
}

}

long revoke_file(file_pages::Source& source, uint64_t first, uint64_t count, FileRevoke mode,
                 bool age_images) {
    if (!source.cache.mappings.count())
        return 0;
    CacheRevocation transaction(source.cache);
    return revoke_cache_pages(transaction, first, count, mode, age_images);
}

long reclaim_immutable_page(cache::Object& object, uint64_t page, bool age) {
    if (object.managed || object.writable)
        return -TU_EINVAL;
    CacheRevocation transaction(object);
    if (auto error = revoke_cache_pages(transaction, page, 1, FileRevoke::reclaim, age))
        return error;
    unsigned removed = 0;
    const auto error = cache::invalidate(object, page, 1, 0, false, false, false, &removed);
    if (error)
        return error;
    if (!removed)
        return -TU_EAGAIN; // A concurrent scavenger already retired this entry.
    cache::evicted(object, page);
    return 0;
}

long compress_owned_page(owned::Page& page, vm::compressed::Scratch& scratch, bool age) {
    const auto begin = clock::now();
    if (age && !owned::cold(page, clock::now(), tuning::get(tuning::compression_age_ms) * 2000000))
        return -TU_EAGAIN;
    uint64_t physical = 0;
    if (!owned::isolate(page, &physical))
        return -TU_EAGAIN;
    const auto token = owned::entry(page);
    bool discarded = false;
    auto visit = [&](bool withdraw) {
        long error = 0;
        owned::Cursor cursor;
        do {
            owned::Alias aliases[32];
            bool stale = false;
            const auto count = owned::snapshot(page, cursor, aliases, 32, stale);
            if (stale)
                error = -TU_EAGAIN;
            for (unsigned i = 0; i < count; ++i) {
                auto& space = *aliases[i].space;
                const auto address = aliases[i].address;
                {
                    Guard topology(space);
                    const auto* region = space.regions.find(address);
                    pmd::split(space, address, address + 1);
                    auto* entry = leaf(space, address);
                    const auto value = entry ? *entry : 0;
                    const bool same = owned::entry_page(value) == &page;
                    const bool resident =
                        (value & (present | inactive)) && (value & address_mask) == physical;
                    if (region && (same || resident)) {
                        if (region->kind != RegionKind::ordinary ||
                            (region->backing->shared && !region->backing->shared->pageable) ||
                            region->backing->file_shared ||
                            region->memory_lock != MemoryLock::unlocked ||
                            resident_pinned(space, address))
                            error = -TU_EBUSY;
                        else if (withdraw && resident && (value & lazy_free)) {
                            __atomic_store_n(entry, uint64_t(0), __ATOMIC_RELEASE);
                            smp::shootdown(&address, 1, false, &space.active_cpus);
                            owned::unmap(page, space, address);
                            owned::release(page);
                            --space.page_count;
                            discarded = true;
                            memory::record(memory::Counter::lazy_discards);
                        } else if (!withdraw && age && resident && (value & accessed) &&
                                   !(value & lazy_free)) {
                            owned::young(page, clock::now());
                            *entry &= ~accessed;
                            smp::shootdown(&address, 1, false, &space.active_cpus);
                            error = -TU_EAGAIN;
                        } else if (withdraw && resident) {
                            *entry = token;
                            __atomic_add_fetch(&space.paged_count, size_t(1), __ATOMIC_RELAXED);
                            smp::shootdown(&address, 1, false, &space.active_cpus);
                            __atomic_sub_fetch(&space.page_count, size_t(1), __ATOMIC_RELAXED);
                            // A speculative zero subpage needs no compressed
                            // payload or locator. Check only after the final
                            // writable translation is gone, and only when a
                            // subsequent fault is guaranteed to return zero.
                            if (age && thp::zero_fill(*region, address) &&
                                tuning::get(tuning::thp_shrink)) {
                                const auto* words = table(physical);
                                size_t i = 0;
                                while (i < 4096 / sizeof(*words) && !words[i])
                                    ++i;
                                if (i == 4096 / sizeof(*words)) {
                                    *entry = 0;
                                    --space.paged_count;
                                    owned::unmap(page, space, address);
                                    owned::release(page);
                                    discarded = true;
                                    memory::record(memory::Counter::folio_shrunk);
                                }
                            }
                        }
                    }
                }
                release_space(space);
            }
        } while (cursor.next);
        return error;
    };
    auto error = visit(false);
    if (!error)
        error = visit(true);
    if (discarded && !owned::inspect(page).mappings) {
        owned::abandon(page);
        return 0; // Last alias gone. The operation lease retires the frame.
    }
    vm::compressed::Handle* encoded = nullptr;
    if (!error) {
        vm::compressed::Failure failure;
        encoded = vm::compressed::compress(scratch, table(physical),
                                           tuning::get(tuning::compression_min_saving), &failure);
        if (!encoded) {
            owned::backoff(page, clock::now() + (failure == vm::compressed::Failure::savings
                                                     ? uint64_t(5000000000)
                                                     : 100000000));
            error = -TU_ENOMEM;
        } else if (!owned::compressed(page, encoded))
            error = -TU_EAGAIN;
        else
            vm::pager::record_pageout(clock::now() - begin);
    }
    if (error) {
        vm::compressed::release(encoded);
        owned::abandon(page);
    }
    return error;
}

static long map_file_attempt(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                             vfs::File& file, file_pages::Source& source, uint64_t offset,
                             bool shared, unsigned allowed, FutureMapping& publication,
                             bool& policy_wait, unsigned mode) {
    if (!bytes || bytes > top - bottom - 4095 || (offset & 4095) ||
        !permissions_valid(permissions) || offset > INT64_MAX || bytes > INT64_MAX - offset)
        return -TU_EINVAL;
    if (permissions & ~allowed)
        return -TU_EACCES;
    if (!start_file_reaper())
        return -TU_ENOMEM;
    bytes = (bytes + 4095) & ~size_t(4095);
    if (source.pager)
        source.pager->gate.lock();
    else
        source.domain->lock();

    struct Unlock {
        file_pages::Source& source;

        ~Unlock() {
            if (source.pager)
                source.pager->gate.unlock();
            else
                source.domain->unlock();
        }
    } unlock{source};

    Guard lock(space);
    if (space.lock_policy_edit) {
        policy_wait = true;
        return -TU_EAGAIN;
    }
    long chosen = 0;
    if (!hint && !mode && bytes >= pmd::bytes && !(offset & pmd::mask) && !space.thp_disabled &&
        source.enter && !source.pager)
        chosen = find_mapping(space, 0, bytes, Arena::mapping, pmd::bytes);
    if (!chosen)
        chosen = choose_mapping(space, hint, bytes, mode);
    if (chosen < 0)
        return chosen;
    auto* r = new_region(chosen, chosen + bytes, permissions);
    if (!r)
        return -TU_ENOMEM;
    if (!prepare_cache_mapping(*r, &source.cache, space)) {
        release_region(r);
        return -TU_ENOMEM;
    }
    __atomic_add_fetch(&file.references, 1u, __ATOMIC_RELAXED);
    r->backing->file = &file;
    r->backing->file_source = &source;
    r->backing->page_cache = &source.cache;
    r->backing->file_shared = shared;
    r->backing->file_allowed = allowed;
    r->offset = offset;
    if (auto error = reserve_mapping(space, *r, publication, mode)) {
        release_region(r);
        return error;
    }
    insert_region(space, *r);
    ++space.generation;
    placed(space, *r, Arena::mapping, hint);
    return long(chosen);
}

long map_file(Space& space, uintptr_t hint, size_t bytes, unsigned permissions, vfs::File& file,
              file_pages::Source& source, uint64_t offset, bool shared, unsigned allowed,
              unsigned mode) {
    if (space.admitted_code_only() && (permissions & execute))
        return -TU_EACCES;
    FutureMapping publication(space);
    for (;;) {
        bool policy_wait = false;
        const auto mapped = map_file_attempt(space, hint, bytes, permissions, file, source, offset,
                                             shared, allowed, publication, policy_wait, mode);
        if (!policy_wait)
            return publication.finish(mapped);
        Guard policy(space, true, false, SpaceWait::lock_policy);
    }
}

#include "user_advice.hpp"

long advise_range(Space& space, uintptr_t address, size_t bytes, unsigned advice) {
    if ((address & 4095) || advice > TU_FADV_DONTNEED)
        return -TU_EINVAL;
    if (!bytes)
        return 0;
    if (!valid_range(address, bytes))
        return -TU_ENOMEM;
    const auto end = address + bytes;
    {
        Guard lock(space, true);
        if (!space.regions.covered(address, end))
            return -TU_ENOMEM;
    }
    // POSIX advice is nondestructive. In particular, DONTNEED never discards
    // a private dirty page or changes its contents on a subsequent fault.
    if (advice != TU_FADV_WILLNEED)
        return 0;
    for (auto at = address; at < end;) {
        Backing* backing = nullptr;
        uint64_t offset = 0;
        const auto start = at;
        {
            Guard lock(space, true);
            auto* region = space.regions.find(at);
            if (!region)
                break; // The already-validated range changed concurrently.
            at = region->end < end ? region->end : end;
            if (region->backing->file_source && (region->permissions & read)) {
                offset = region->offset + start - region->begin;
                backing = region->backing;
                retain_backing(*backing);
            }
        }
        if (backing) {
            if (!backing->file_source->pager)
                backing->file_source->request_prefetch(offset, at - start);
            release_backing(*backing);
        }
    }
    return 0;
}

long sync_file_range(Space& space, uintptr_t address, size_t bytes) {
    if (!bytes || !page_range(address, bytes))
        return -TU_EINVAL;
    // Pin one description at a time. Never enter a filesystem with VM locks held.
    const auto end = address + bytes;
    for (auto at = address; at < end;) {
        Backing* backing = nullptr;
        {
            Guard lock(space, true);
            auto* r = space.regions.find(at);
            if (!r)
                return -TU_ENOMEM;
            at = r->end < end ? r->end : end;
            if (r->backing->file_source && r->backing->file_shared) {
                backing = r->backing;
                retain_backing(*backing);
            }
        }
        if (backing) {
            // The mapping pins its open description, even after close(2).
            // Like fdatasync, persist allocation and conversion metadata as
            // well as the dirty pages. Only the filesystem can close that
            // transaction. A page-cache drain alone can leave a durable hole.
            const auto error = vfs::sync(*backing->file, vfs::SyncIntent::data);
            release_backing(*backing);
            if (error)
                return error;
        }
    }
    return 0;
}

namespace {
bool lockable(const Region& region) {
    return region.kind == RegionKind::ordinary && region.code != CodeState::reserved;
}

// Wire populated pages at the same publication point as mlock. Backing
// edits, COW and later faults adjust the count on each PTE replacement.
void commit_memory_lock(Space& space, Region& region, bool acquire) {
    visit_leaves(space, region.begin, region.end, false, [&](auto, auto*, auto value) {
        owned::lock_mapping(value & address_mask, acquire);
    });
    region.memory_lock = acquire ? MemoryLock::locked : MemoryLock::unlocked;
}

bool leaf_resident(Space& space, uintptr_t address) {
    const auto* entry = leaf(space, address);
    return entry && !owned::entry_page(*entry) && (*entry & (present | inactive));
}

long populate_lock_range(Space& space, uintptr_t begin, uintptr_t end, bool publication,
                         bool skip_inaccessible) {
    for (auto at = begin; at < end;) {
        {
            Guard topology(space, true);
            auto* region = space.regions.find(at);
            if (!region) {
                region = space.regions.lower_bound(at);
                if (!region || region->begin >= end)
                    break;
                at = region->begin;
            }
            if (region->memory_lock != MemoryLock::preparing ||
                region->lock_publication != publication ||
                (skip_inaccessible && !region->permissions)) {
                at = region->end;
                continue;
            }
            PageGuard page(space, at);
            if (leaf_resident(space, at)) {
                at += 4096;
                continue;
            }
        }
        const auto fault = populate(space, at, false, false, false);
        if (fault != FaultResult::resolved)
            return fault == FaultResult::unmapped || fault == FaultResult::protection ||
                           fault == FaultResult::backing_eof
                       ? -TU_ENOMEM
                       : -TU_EAGAIN;
        at += 4096;
    }
    return 0;
}

bool resident_extent(Space& space, const Region& region) {
    for (auto at = region.begin; at < region.end; at += 4096)
        if (!leaf_resident(space, at))
            return false;
    return true;
}

long unlock_memory(Space& space, uintptr_t begin, uintptr_t end, bool all) {
    Guard topology(space, false, false, SpaceWait::publication);
    if (!all && !space.regions.covered(begin, end))
        return -TU_ENOMEM;
    bool changed = false;
    for (auto* region = space.regions.first_overlap(begin, end); region && region->begin < end;
         region = space.regions.lower_bound(region->end)) {
        if (!all && !lockable(*region))
            return -TU_ENOMEM;
        changed |= region->memory_lock == MemoryLock::locked;
    }
    if (!changed)
        return 0;
    RegionSplits splits(space, begin, end);
    if (!all && !splits.prepare())
        return -TU_ENOMEM;
    splits.commit();
    for (auto* region = space.regions.lower_bound(begin); region && region->begin < end;
         region = space.regions.lower_bound(region->end)) {
        if (region->memory_lock == MemoryLock::locked) {
            commit_memory_lock(space, *region, false);
            space.locked_bytes -= region->end - region->begin;
        }
    }
    coalesce(space, begin, end);
    ++space.generation;
    return 0;
}

long lock_memory(Space& space, uintptr_t begin, uintptr_t end, bool all, uint64_t limit) {
    size_t reserved = 0;
    {
        Guard topology(space, false, false, SpaceWait::publication);
        if (!all && !space.regions.covered(begin, end))
            return -TU_ENOMEM;
        for (auto* region = space.regions.first_overlap(begin, end); region && region->begin < end;
             region = space.regions.lower_bound(region->end)) {
            if (!all && !lockable(*region))
                return -TU_ENOMEM;
            if (lockable(*region) && region->memory_lock == MemoryLock::unlocked) {
                const auto first = begin > region->begin ? begin : region->begin;
                const auto last = end < region->end ? end : region->end;
                reserved += last - first;
            }
        }
        if (!reserved)
            return 0;
        if (space.locked_bytes > limit || reserved > limit - space.locked_bytes)
            return -TU_ENOMEM;
        RegionSplits splits(space, begin, end);
        if (!all && !splits.prepare())
            return -TU_ENOMEM;
        splits.commit();
        for (auto* region = space.regions.lower_bound(begin); region && region->begin < end;
             region = space.regions.lower_bound(region->end))
            if (lockable(*region) && region->memory_lock == MemoryLock::unlocked)
                region->memory_lock = MemoryLock::preparing;
        space.locked_bytes += reserved;
        ++space.generation;
    }

    // Fault through the ordinary backing paths with no VM locks held. Pending
    // marks keep reclaim out, while unmap can still retire a replaced VMA.
    long result = populate_lock_range(space, begin, end, false, all);

    Guard topology(space, false, false, SpaceWait::publication);
    size_t remaining = 0;
    for (auto* region = space.regions.first_overlap(begin, end); region && region->begin < end;
         region = space.regions.lower_bound(region->end)) {
        if (region->memory_lock != MemoryLock::preparing)
            continue;
        remaining += region->end - region->begin;
        // An explicit backing edit can still invalidate the old layout. Never
        // publish success if that raced this population pass.
        if (!result && (!all || region->permissions) && !resident_extent(space, *region))
            result = -TU_EAGAIN;
    }
    if (!result && remaining != reserved)
        result = -TU_ENOMEM;
    for (auto* region = space.regions.first_overlap(begin, end); region && region->begin < end;
         region = space.regions.lower_bound(region->end))
        if (region->memory_lock == MemoryLock::preparing) {
            if (result)
                region->memory_lock = MemoryLock::unlocked;
            else
                commit_memory_lock(space, *region, true);
        }
    if (result)
        space.locked_bytes -= remaining;
    coalesce(space, begin, end);
    ++space.generation;
    return result;
}
}

long memory_lock(Space& space, uint64_t operation, uintptr_t address, size_t bytes,
                 uint64_t limit) {
    if (operation > TU_MUNLOCKALL)
        return -TU_EINVAL;
    const bool all = operation == TU_MLOCKALL || operation == TU_MUNLOCKALL;
    const bool lock = operation == TU_MLOCK || operation == TU_MLOCKALL;
    uintptr_t begin = bottom, end = top;
    if (all) {
        if (bytes || (lock ? !address || (address & ~(TU_MCL_CURRENT | TU_MCL_FUTURE)) : address))
            return -TU_EINVAL;
    } else {
        if (!bytes)
            return 0;
        if (!valid_range(address, bytes))
            return -TU_ENOMEM;
        begin = address & ~uintptr_t(4095);
        end = (address + bytes + 4095) & ~uintptr_t(4095);
    }
    if (!space.memory_lock_operation.lock())
        return -TU_EINTR;
    if (all) {
        Guard topology(space);
        __atomic_store_n(&space.lock_policy_edit, true, __ATOMIC_RELEASE);
    }
    if (all) {
        // Drain extents admitted by the old policy with new admission closed.
        Guard topology(space, false, false, SpaceWait::publication);
    }
    const auto result =
        lock ? (!all || (address & TU_MCL_CURRENT) ? lock_memory(space, begin, end, all, limit) : 0)
             : unlock_memory(space, begin, end, all);
    if (all) {
        Guard topology(space);
        if (!result)
            space.future_memory_lock = lock && (address & TU_MCL_FUTURE);
        __atomic_store_n(&space.lock_policy_edit, false, __ATOMIC_RELEASE);
    }
    if (all)
        space.resize_queue.wake_all();
    space.memory_lock_operation.unlock();
    return result;
}

static long map_shared_attempt(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                               SharedObject& object, size_t offset, unsigned allowed,
                               const SharedAttachment* attachment, bool beyond_eof,
                               FutureMapping& publication, bool& resizing, unsigned mode,
                               bool private_copy) {
    if (!bytes || bytes > top - bottom - 4095 || (offset & 4095) || (permissions & ~(read | write)))
        return -TU_EINVAL;
    bytes = (bytes + 4095) & ~size_t(4095);

    allowed &= read | write;
    if (permissions & ~allowed)
        return -TU_EACCES;
    Guard guard(space, false, false, SpaceWait::lock_policy);
    long chosen = 0;
    if (!hint && !mode && object.pageable && !private_copy && !(offset & pmd::mask) &&
        bytes >= pmd::bytes && !space.thp_disabled)
        chosen = find_mapping(space, 0, bytes, Arena::mapping, pmd::bytes);
    if (!chosen)
        chosen = choose_mapping(space, hint, bytes, mode);
    if (chosen < 0)
        return chosen;
    if (attachment && hint && uintptr_t(chosen) != hint)
        return -TU_EINVAL;
    auto* region = new_region(chosen, chosen + bytes, permissions);
    if (!region)
        return -TU_ENOMEM;
    bool retry = false;
    if (!prepare_mapping(*region, &object, space, &retry)) {
        release_region(region);
        resizing = retry;
        return retry ? -TU_EAGAIN : -TU_ENOMEM;
    }
    bool permitted;
    long mapping_error = -TU_EPERM;
    {
        LockedIrq seal_guard(object.seal_lock);
        if (!private_copy &&
            (shared_seals(object) & (TU_SHM_SEAL_WRITE | TU_SHM_SEAL_FUTURE_WRITE)))
            allowed &= ~write;
        const auto extent = (object.bytes + 4095) & ~size_t(4095);
        const size_t maximum = beyond_eof ? size_t(INT64_MAX) + 1 : extent;
        const bool in_range = offset <= maximum && bytes <= maximum - offset;
        if (!in_range)
            mapping_error = -TU_EINVAL;
        permitted = !(permissions & ~allowed) && in_range;
        if (permitted) {
            ++object.mapping_leases;
            if (!private_copy && (allowed & write))
                ++object.writable_leases;
            retain_shared(object);
            region->backing->shared = &object;
            region->backing->shared_allowed = allowed;
            region->backing->beyond_eof = beyond_eof;
            region->backing->private_copy = private_copy;
        }
    }
    if (!permitted) {
        release_region(region);
        return mapping_error;
    }
    AttachedShared* entry = nullptr;
    if (attachment) {
        auto* storage = metadata(sizeof(AttachedShared));
        if (!storage) {
            release_region(region);
            return -TU_ENOMEM;
        }
        entry = new (storage) AttachedShared{{}, *attachment};
        entry->value.address = chosen;
        entry->value.bytes = bytes;
    }
    region->offset = offset;
    if (auto error = reserve_mapping(space, *region, publication, mode)) {
        memory::deallocate(entry);
        release_region(region);
        return error;
    }
    insert_region(space, *region);
    if (entry)
        publish_attachment(space, *entry);
    ++space.generation;
    placed(space, *region, Arena::mapping, hint);
    return long(chosen);
}

long map_shared(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                SharedObject& object, size_t offset, unsigned allowed,
                const SharedAttachment* attachment, bool beyond_eof, unsigned mode,
                bool private_copy) {
    if (space.admitted_code_only() && (permissions & execute))
        return -TU_EACCES;
    for (;;) {
        FutureMapping publication(space);
        bool resizing = false;
        const auto result =
            map_shared_attempt(space, hint, bytes, permissions, object, offset, allowed, attachment,
                               beyond_eof, publication, resizing, mode, private_copy);
        if (!resizing)
            return publication.finish(result);
        wait_resize(object);
    }
}

bool create_main_stack(Space& space, uintptr_t high, uint64_t limit) {
    const size_t bytes =
        limit < initial_stack_bytes ? size_t(limit) & ~size_t(4095) : initial_stack_bytes;
    if (!bytes || (high & 4095) || high < bottom + bytes + stack_guard_bytes || high > top)
        return false;
    Guard lock(space);
    if (space.main_stack_top || space.regions.first_overlap(high - bytes - stack_guard_bytes, high))
        return false;
    auto* stack = new_region(high - bytes, high, read | write);
    auto* guard = new_region(high - bytes - stack_guard_bytes, high - bytes, 0);
    if (!stack || !guard) {
        if (stack)
            release_region(stack);
        if (guard)
            release_region(guard);
        return false;
    }
    guard->kind = RegionKind::stack_guard;
    insert_region(space, *guard);
    insert_region(space, *stack);
    space.main_stack_top = high;
    space.main_stack_low = high - bytes;
    ++space.generation;
    return true;
}

bool main_stack_extent(Space& space, uintptr_t& base, size_t& bytes) {
    Guard guard(space, true);
    const auto high = space.main_stack_top, low = space.main_stack_low;
    if (!low || low >= high)
        return false;
    // The moving guard must still fit below the stack after growth. Find
    // its predecessor without a linear walk over the process's mappings.
    base = bottom + stack_guard_bytes;
    for (auto* region = space.regions.root(); region;) {
        if (region->end <= low - stack_guard_bytes) {
            base = region->end + stack_guard_bytes;
            region = region->right;
        } else {
            region = region->left;
        }
    }
    const auto limit = main_stack_limit(space) & ~uint64_t(4095);
    if (high - base > limit)
        base = high - limit;
    if (base > low)
        base = low; // Lowering RLIMIT_STACK does not revoke existing pages.
    bytes = high - base;
    return true;
}

bool grow_main_stack(Space& space, uintptr_t address, uint64_t limit) {
    Guard lock(space, false, false, SpaceWait::lock_policy);
    const auto low = space.main_stack_low, high = space.main_stack_top;
    const auto requested = address & ~uintptr_t(4095);
    auto target = requested;
    if (!low || address >= low || target < bottom + stack_guard_bytes || high - target > limit)
        return false;
    auto* guard = space.regions.find(low - 1);
    auto* stack = space.regions.find(low);
    if (!guard || guard->kind != RegionKind::stack_guard || guard->end != low || !stack ||
        stack->begin != low || stack->kind != RegionKind::ordinary || stack->backing->shared ||
        stack->backing->file_source || stack->backing->data || stack->backing->image.size())
        return false; // Explicit unmapping/remapping does not recreate a stack.
    // Amortize topology edits across sequential stack probes/faults. Limits
    // and neighboring mappings still decide whether the speculative chunk fits.
    const auto chunk = requested & ~uintptr_t(initial_stack_bytes - 1);
    if (chunk >= bottom + stack_guard_bytes && high - chunk <= limit &&
        space.regions.first_overlap(chunk - stack_guard_bytes, low) == guard)
        target = chunk;
    const bool lock_growth = space.future_memory_lock;
    if (lock_growth) {
        const auto quota = memory_lock_limit(space);
        if (space.locked_bytes > quota || low - requested > quota - space.locked_bytes)
            return false;
        if (low - target > quota - space.locked_bytes)
            target = requested; // Charge the needed growth before speculating ahead.
    }
    // Reserve a moving gap before the lowest usable page. Never grow through
    // another mapping, even if a large frame jumped entirely over the old gap.
    if (space.regions.first_overlap(target - stack_guard_bytes, low) != guard)
        return false;
    // Replace only zero-fill origin metadata. Existing resident/COW PTEs stay
    // untouched, and fork siblings retain their own origin and topology.
    const bool preserve = lock_growth || stack->memory_lock != MemoryLock::unlocked;
    auto* grown = new_region(target, preserve ? low : stack->end, stack->permissions);
    if (!grown)
        return false;
    grown->protection_key = stack->protection_key;
    if (lock_growth) {
        if (!populate_zero_locked(space, *grown)) {
            release_region(grown);
            return false;
        }
        commit_memory_lock(space, *grown, true);
        space.locked_bytes += low - target;
    }
    space.regions.remove(guard->begin);
    if (!preserve)
        space.regions.remove(stack->begin);
    guard->begin = target - stack_guard_bytes;
    guard->end = target;
    insert_region(space, *guard);
    insert_region(space, *grown);
    space.main_stack_low = target;
    ++space.generation;
    if (!preserve)
        release_region(stack);
    return true;
}

void restrict_code(Space& space, bool keep_jit) {
    Guard guard(space);
    space.restricted_code = true;
    if (!keep_jit)
        space.jit_disabled = true;
}

static bool may_compile(const Space& space, uint32_t uid) {
    if (space.jit_disabled || __atomic_load_n(&space.process_owners, __ATOMIC_ACQUIRE) != 1)
        return false;
    const auto* profile = space.cap_generation;
    return profile ? (profile->spec.service_flags & TU_CAP_JIT_CODE) && profile->admits(uid)
                   : !space.image_code_only;
}

// Reserved JIT ranges have neither mappings nor compressed backing. Check all
// slices: a compiler can reuse an extent spanning several retired batches.
static bool code_reservation(const Space& space, uintptr_t begin, uintptr_t end) {
    for (auto at = begin; at < end;) {
        const auto* region = space.regions.find(at);
        if (!region || region->code != CodeState::reserved)
            return false;
        at = region->end;
    }
    return true;
}

static long map_private(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                        CodeState code, uint32_t uid, Arena arena, unsigned mode = 0) {
    if (space.admitted_code_only() && (permissions & execute))
        return -TU_EACCES;
    if (!bytes || bytes > top - bottom - 4095 || !permissions_valid(permissions))
        return -TU_EINVAL;
    bytes = (bytes + 4095) & ~size_t(4095);
    FutureMapping publication(space);
    uintptr_t chosen = 0;
    {
        Guard guard(space, false, false, SpaceWait::lock_policy);
        if (code != CodeState::none && !may_compile(space, uid))
            return -TU_EACCES;
        const bool commit = code == CodeState::draft && hint;
        if (commit) {
            if (!page_range(hint, bytes) || !code_reservation(space, hint, hint + bytes))
                return -TU_EINVAL;
            chosen = hint;
        } else if (!mode && !hint && (arena == Arena::mapping || arena == Arena::heap) &&
                   bytes >= pmd::bytes && !space.thp_disabled) {
            chosen = find_mapping(space, hint, bytes, arena, pmd::bytes);
        }
        if (!chosen) {
            const auto result = choose_mapping(space, hint, bytes, mode, arena);
            if (result < 0)
                return result;
            chosen = result;
        }
        auto* region = new_region(chosen, chosen + bytes, permissions);
        if (!region)
            return -TU_ENOMEM;
        region->backing->anonymous = code == CodeState::none;
        region->code = code;
        if (code == CodeState::draft) {
            // Fund the entire compiler batch up front. An allocation failure
            // must be reportable before the emitter starts copying instructions.
            const auto limit = memory_lock_limit(space);
            if (space.future_memory_lock &&
                (space.locked_bytes > limit || bytes > limit - space.locked_bytes)) {
                release_region(region);
                return -TU_EAGAIN;
            }
            RegionSplits splits(space, chosen, chosen + bytes);
            if ((commit && !splits.prepare()) || !populate_zero_locked(space, *region)) {
                release_region(region);
                return -TU_ENOMEM;
            }
            if (commit) {
                // Everything fallible preceded this point. The topology guard
                // excludes any intervening mapping or fault in the reservation.
                splits.commit();
                while (auto* slice = space.regions.first_overlap(chosen, chosen + bytes)) {
                    space.regions.remove(slice->begin);
                    release_region(slice);
                }
            }
            if (space.future_memory_lock) {
                commit_memory_lock(space, *region, true);
                space.locked_bytes += bytes;
            }
            space.draft_bytes += bytes;
        } else if (code == CodeState::none) {
            if (auto error = reserve_mapping(space, *region, publication, mode)) {
                release_region(region);
                return error;
            }
        }
        insert_region(space, *region);
        ++space.generation;
        placed(space, *region, arena, hint);
    }
    return publication.finish(long(chosen));
}

long map_anonymous_checked(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                           Arena arena, unsigned mode) {
    return map_private(space, hint, bytes, permissions, CodeState::none, 0, arena, mode);
}

long jit_control(Space& space, unsigned operation, uintptr_t address, size_t bytes, uint32_t uid) {
    if (operation == TU_JIT_ALLOCATE || operation == TU_JIT_RESERVE) {
        if (address)
            return -TU_EINVAL;
        const bool reserve = operation == TU_JIT_RESERVE;
        return map_private(space, 0, bytes, reserve ? 0 : read | write,
                           reserve ? CodeState::reserved : CodeState::draft, uid, Arena::jit);
    }
    if (operation == TU_JIT_COMMIT) {
        if (!address)
            return -TU_EINVAL;
        const auto result = map_private(space, address, bytes, read | write, CodeState::draft, uid,
                                        Arena::jit);
        return result < 0 ? result : 0;
    }

    Guard guard(space, false, false, SpaceWait::lock_policy);
    if (operation == TU_JIT_QUERY || operation == TU_JIT_DISABLE) {
        if (address || bytes)
            return -TU_EINVAL;
        if (operation == TU_JIT_QUERY)
            return may_compile(space, uid);
        if (__atomic_load_n(&space.process_owners, __ATOMIC_ACQUIRE) != 1)
            return -TU_EBUSY;
        space.jit_disabled = true;
        return 0;
    }
    const bool discard = operation == TU_JIT_DISCARD;
    if ((!discard && operation != TU_JIT_PUBLISH) || !bytes || bytes > top - bottom - 4095)
        return -TU_EINVAL;
    bytes = (bytes + 4095) & ~size_t(4095);
    if (!page_range(address, bytes))
        return -TU_EINVAL;
    if (!discard && !may_compile(space, uid))
        return -TU_EACCES;

    // mlock can split a draft. All slices must cover one original reservation,
    // without holes, remapped pages or pieces inherited from another process.
    const auto end = address + bytes;
    const auto* first = space.regions.find(address);
    if (!first || first->begin != address || first->backing->bytes != bytes ||
        (first->code != CodeState::draft && !(discard && first->code == CodeState::sealed)))
        return -TU_EINVAL;
    for (auto at = address; at < end;) {
        const auto* r = space.regions.find(at);
        if (!r || r->code != first->code || r->backing != first->backing ||
            r->offset != at - address || r->end > end)
            return -TU_EINVAL;
        at = r->end;
    }
    if (discard) {
        if (has_residency_pin(space, address, end))
            return -TU_EBUSY;
        // Release frames and compressed locators, never reopen code. Reuse
        // the empty range metadata so retirement requires no free memory.
        if (first->code == CodeState::draft)
            space.draft_bytes -= bytes;
        retire_leaves(space, address, end);
        for (auto* r = space.regions.lower_bound(address); r && r->begin < end;
             r = space.regions.lower_bound(r->end)) {
            if (r->memory_lock != MemoryLock::unlocked)
                space.locked_bytes -= r->end - r->begin;
            r->memory_lock = MemoryLock::unlocked;
            r->permissions = 0;
            r->code = CodeState::reserved;
        }
        ++space.generation;
        return 0;
    }

    // Topology excludes faults, checked writes and COW while both phases run.
    // Retire *all* writable translations before making even the first page RX.
    // A nonresident page is restored from the region's final permissions.
    const auto invalidate = [&] {
        if (bytes == 4096)
            smp::shootdown(&address, 1, false, &space.active_cpus);
        else
            smp::shootdown(nullptr, 0, true, &space.active_cpus);
    };
    for (auto at = next_resident(space.root, 39, 0, address, end); at < end;
         at = next_resident(space.root, 39, 0, at + 4096, end))
        __atomic_fetch_and(leaf(space, at), ~(writable | cow | (1ull << 6)), __ATOMIC_RELEASE);
    invalidate();
    for (auto* r = space.regions.lower_bound(address); r && r->begin < end;
         r = space.regions.lower_bound(r->end)) {
        r->permissions = read | execute;
        r->code = CodeState::sealed;
    }
    // Clear dirty again after the last cached writer has retired. On CET
    // machines a dirty, read-only PTE is reserved for shadow-stack writes.
    for (auto at = next_resident(space.root, 39, 0, address, end); at < end;
         at = next_resident(space.root, 39, 0, at + 4096, end))
        __atomic_fetch_and(leaf(space, at), ~(nx | (1ull << 6)), __ATOMIC_RELEASE);
    invalidate();
    space.draft_bytes -= bytes;
    ++space.generation;
    return 0;
}

uintptr_t map_anonymous(Space& space, uintptr_t hint, size_t bytes, unsigned permissions,
                        Arena arena) {
    const auto address = map_anonymous_checked(space, hint, bytes, permissions, arena);
    return address < 0 ? 0 : uintptr_t(address);
}

static bool unmap_locked(Space& space, uintptr_t address, size_t bytes, bool shadow) {
    // SysV attachment metadata owns a complete reserved extent. Reject partial
    // removal rather than later detaching unrelated mappings placed in holes.
    if (splits_attachment(space, address, address + bytes))
        return false;
    for (auto* region = space.regions.first_overlap(address, address + bytes);
         region && region->begin < address + bytes;
         region = space.regions.lower_bound(region->end)) {
        if (region->lock_publication || region->kind == RegionKind::device ||
            region->kind == RegionKind::service || region->kind == RegionKind::user_helper ||
            region->kind == RegionKind::kernel_page || region->kind == RegionKind::stack_guard ||
            (region->kind == RegionKind::shadow_stack) != shadow)
            return false;
        if (shadow && (region->begin != address || region->end != address + bytes))
            return false;
    }
    RegionSplits splits(space, address, address + bytes);
    if (!splits.prepare()) {
        return false;
    }
    pmd::split(space, address, address + bytes);
    splits.commit();
    if (space.main_stack_low >= address && space.main_stack_low < address + bytes) {
        space.main_stack_low = space.main_stack_top = 0;
    }
    // Walk reserved extents, not every page in the requested span. Sparse
    // unmaps can cover terabytes of holes without scanning their absent PTEs.
    while (auto* region = space.regions.first_overlap(address, address + bytes)) {
        retire_leaves(space, region->begin, region->end);
        // Reuse freed VA before extending the allocation frontier. Ancestor
        // tables remain published for nonfaulting futex readers, so monotonically
        // advancing the hint would accumulate empty tables during thread churn.
        if (auto arena = region->backing->arena; arena != Arena::none) {
            auto& cursor = space.layout[arena];
            if (region->begin < cursor.next)
                cursor.next = region->begin;
        }
        // Ancestor table pages stay allocated until space exit for IRQ-masked
        // futex readers. Region/backing references can retire after leaf flushes.
        space.regions.remove(region->begin);
        if (region->code == CodeState::draft)
            space.draft_bytes -= region->end - region->begin;
        if (region->memory_lock != MemoryLock::unlocked)
            space.locked_bytes -= region->end - region->begin;
        release_region(region);
    }
    while (auto* node = space.attachments.lower_bound(address + 1)) {
        if (node->key > address + bytes)
            break;
        retire_attachment(space, *static_cast<AttachedShared*>(node->object));
    }

    ++space.generation;
    return true;
}

#include "user_remap.hpp"

namespace {
bool FutureMapping::reserve(Region* const* regions, size_t count) {
    if (!space_.future_memory_lock)
        return true;
    size_t bytes = 0;
    for (size_t i = 0; i < count; ++i)
        if (lockable(*regions[i]))
            bytes += regions[i]->end - regions[i]->begin;
    if (!bytes)
        return true;
    const auto limit = memory_lock_limit(space_);
    if (space_.locked_bytes > limit || bytes > limit - space_.locked_bytes)
        return false;
    begin_ = regions[0]->begin;
    end_ = regions[count - 1]->end;
    for (size_t i = 0; i < count; ++i) {
        regions[i]->lock_publication = true;
        if (lockable(*regions[i]))
            regions[i]->memory_lock = MemoryLock::preparing;
    }
    space_.locked_bytes += bytes;
    __atomic_add_fetch(&space_.lock_publications, 1u, __ATOMIC_RELEASE);
    return true;
}

long FutureMapping::finish(long address) {
    if (!begin_)
        return address;
    auto result = populate_lock_range(space_, begin_, end_, true, true);
    {
        Guard topology(space_);
        for (auto* region = space_.regions.lower_bound(begin_); region && region->begin < end_;
             region = space_.regions.lower_bound(region->end)) {
            if (!region->lock_publication)
                debug::panic("user-vm", "future-locked mapping lost publication guard");
            if (!result && region->memory_lock == MemoryLock::preparing && region->permissions &&
                !resident_extent(space_, *region))
                result = -TU_EAGAIN;
        }
        for (auto* region = space_.regions.lower_bound(begin_); region && region->begin < end_;
             region = space_.regions.lower_bound(region->end)) {
            region->lock_publication = false;
            if (!result && region->memory_lock == MemoryLock::preparing)
                commit_memory_lock(space_, *region, true);
        }
        if (result && !unmap_locked(space_, begin_, end_ - begin_, false))
            debug::panic("user-vm", "future-locked mapping lost rollback extent");
        __atomic_sub_fetch(&space_.lock_publications, 1u, __ATOMIC_RELEASE);
    }
    space_.resize_queue.wake_all();
    return result ? -TU_EAGAIN : address;
}
}

static bool unmap_range(Space& space, uintptr_t address, size_t bytes, bool shadow) {
    if (!page_range(address, bytes))
        return false;
    Guard guard(space);
    return unmap_locked(space, address, bytes, shadow);
}

long unmap_checked(Space& space, uintptr_t address, size_t bytes) {
    if (!page_range(address, bytes))
        return -TU_EINVAL;
    Guard guard(space, false, false, SpaceWait::publication);
    if (splits_attachment(space, address, address + bytes))
        return -TU_EINVAL;
    return unmap_locked(space, address, bytes, false) ? 0 : -TU_ENOMEM;
}

bool unmap_shared_if(Space& space, uintptr_t address, size_t bytes, uint64_t identity) {
    if (!identity || !page_range(address, bytes))
        return false;
    Guard guard(space);
    if (!space.regions.covered(address, address + bytes))
        return false;
    for (auto* region = space.regions.first_overlap(address, address + bytes);
         region && region->begin < address + bytes; region = space.regions.lower_bound(region->end))
        if (region->kind != RegionKind::ordinary || !region->backing->shared ||
            shared_identity(*region->backing->shared) != identity)
            return false;
    return unmap_locked(space, address, bytes, false);
}

long detach_shared(Space& space, uintptr_t address) {
    Guard guard(space);
    auto* node = space.attachments.lower_bound(static_cast<unsigned __int128>(address) + 1);
    if (node) {
        const auto& value = static_cast<AttachedShared*>(node->object)->value;
        if (value.address == address)
            return unmap_locked(space, address, value.bytes, false) ? 0 : -TU_ENOMEM;
    }
    return -TU_EINVAL;
}

bool unmap(Space& space, uintptr_t address, size_t bytes) {
    return unmap_range(space, address, bytes, false);
}

bool release_shadow_stack(Space& space, uintptr_t base) {
    return unmap_range(space, base, shadow_reservation_bytes, true);
}

static bool install_shadow_page(Space& space, const Region& region, uintptr_t address) {
    auto* entry = leaf(space, address, true);
    if (!entry || *entry)
        return false;
    const auto physical = new_frame(space.budget());
    if (!physical)
        return false;
    if (!seal_shadow_frame(physical) || !map_frame(physical, space, address, region)) {
        release_frame(physical);
        return false;
    }
    // D=1 with R/W=0 is the architectural shadow-stack encoding. The
    // supervisor direct alias has already been sealed read-only.
    __atomic_store_n(entry, physical | present | user | nx | (1ull << 6), __ATOMIC_RELEASE);
    ++space.page_count;
    return true;
}

bool populate_shadow_page(Space& space, uintptr_t base, uintptr_t address) {
    Guard guard(space);
    const auto* region = space.regions.find(address);
    return !(address & 4095) && region && region->kind == RegionKind::shadow_stack &&
           region->begin == base && address >= base + 4096 && address < region->end - 4096 &&
           install_shadow_page(space, *region, address);
}

uintptr_t map_shadow_stack(Space& space) {
    uintptr_t base = 0;
    bool ok = true;
    {
        Guard guard(space);
        base = find_mapping(space, 0, shadow_reservation_bytes, Arena::shadow);
        if (!base || !map_locked(space, base, shadow_reservation_bytes, read, true))
            return 0;
        auto& region = *space.regions.find(base);
        region.kind = RegionKind::shadow_stack;
        placed(space, region, Arena::shadow);
        const uintptr_t end = base + 4096 + shadow_stack_bytes;
        for (auto address = end - shadow_initial_bytes; address < end; address += 4096) {
            if (!install_shadow_page(space, *space.regions.find(base), address)) {
                ok = false;
                break;
            }
        }
    }
    if (!ok) {
        release_shadow_stack(space, base);
        return 0;
    }
    return base;
}

bool write_shadow_stack(Space& space, uintptr_t address, uint64_t value) {
    Guard guard(space, true);
    PageGuard page(space, address);
    const auto* region = space.regions.find(address);
    if (!region || region->kind != RegionKind::shadow_stack || (address & 7) ||
        address < region->begin + 4096 || address >= region->end - 4096)
        return false;
    const auto* entry = leaf(space, address);
    if (!entry || !(*entry & present))
        return false;
    // Only this audited helper accesses user virtual storage directly. The
    // topology/page leases prevent unmapping; IRQ exclusion pins the active CR3.
    x86::IrqGuard irq;
    if (x86::current_cpu().user_space != &space)
        return false;
    const auto pkru = x86::xstate::read_pkru();
    x86::xstate::write_pkru(0);
    asm volatile("wrussq %1,(%0)" : : "r"(address), "r"(value) : "memory");
    x86::xstate::write_pkru(pkru);
    return true;
}

long protect_checked(Space& space, uintptr_t address, size_t bytes, unsigned permissions) {
    if (!page_range(address, bytes) || !permissions_valid(permissions))
        return -TU_EINVAL;
    Guard guard(space, false, false, SpaceWait::publication);
    for (auto* region = space.regions.first_overlap(address, address + bytes);
         region && region->begin < address + bytes; region = space.regions.lower_bound(region->end))
        if (region->kind != RegionKind::ordinary)
            return -TU_EPERM;
        else if (region->code != CodeState::none)
            return -TU_EACCES;
        // ld.so may restore RX after protecting the full reservation NONE.
        // Admit that only for an ELF segment that could never be writable.
        // Pre-ceiling images with broad maxima get no such exception.
        else if (space.restricted_code &&
                 (((permissions & execute) && !(region->permissions & execute) &&
                   !(region->backing->image.size() &&
                     region->backing->image_allowed == (read | execute))) ||
                  ((permissions & write) && (region->permissions & execute))))
            return -TU_EACCES;
        else if (space.image_code_only && (permissions & execute) && !region->backing->image.size())
            return -TU_EACCES;
        else if (region->backing->image.size() && (permissions & ~region->backing->image_allowed))
            return -TU_EACCES;
        else if (region->backing->file_source && (permissions & ~region->backing->file_allowed))
            return -TU_EACCES;
        else if (region->backing->shared && (permissions & ~region->backing->shared_allowed))
            return -TU_EACCES;
    if (!space.regions.covered(address, address + bytes)) {
        return -TU_ENOMEM;
    }
    RegionSplits splits(space, address, address + bytes);
    if (!splits.prepare()) {
        return -TU_ENOMEM;
    }
    pmd::split(space, address, address + bytes);
    splits.commit();
    for (auto* region = space.regions.lower_bound(address);
         region && region->begin < address + bytes;
         region = space.regions.lower_bound(region->end)) {
        region->permissions = permissions;
    }
    const auto end = address + bytes;
    for (auto cursor = next_resident(space.root, 39, 0, address, end); cursor < end;
         cursor = next_resident(space.root, 39, 0, cursor + 4096, end)) {
        auto* entry = leaf(space, cursor);
        // A newly writable private mapping may still reference a fork sibling.
        // Always take the COW fault rather than granting write to a shared frame.
        auto value =
            (*entry & ~(writable | (1ull << 6) | cow | nx | present | inactive | lazy_free)) |
            (permissions ? present : inactive) |
            ((permissions & write) ? (space.regions.find(cursor)->backing->shared_writes() ||
                                              exclusive_frame(*entry & address_mask)
                                          ? writable
                                          : cow)
                                   : 0) |
            ((permissions & execute) ? 0 : nx);
        if (space.regions.find(cursor)->backing->file_shared)
            value &= ~(writable | cow);
        __atomic_store_n(entry, value, __ATOMIC_RELEASE);
    }
    smp::shootdown(nullptr, 0, true, &space.active_cpus);
    coalesce(space, address, address + bytes);
    ++space.generation;
    return 0;
}

bool protect(Space& space, uintptr_t address, size_t bytes, unsigned permissions) {
    return protect_checked(space, address, bytes, permissions) == 0;
}

long copy_resident(Space& space, uintptr_t address, const vfs::ResidentIo& io) {
    return transfer_resident(space, address, io);
}

bool copy_from(Space& space, void* output, uintptr_t address, size_t bytes) {
    return transfer(space, address, output, bytes, false);
}

bool copy_to(Space& space, uintptr_t address, const void* input, size_t bytes) {
    return transfer(space, address, const_cast<void*>(input), bytes, true);
}

bool install_clock_page(Space& space) {
    memory::Mapping mapping;
    if (!memory::query({uintptr_t(&clock::user_page())}, mapping) ||
        mapping.cache != memory::Cache::write_back || (mapping.physical.value & 4095))
        return false;
    Guard guard(space);
    if (space.clock_page)
        return false;
    const size_t bytes = 4096 + clock::user_page().extra_floor_bytes;
    const size_t prefix = space.abi == ExecutionAbi::linux_x86_64 ? 4096 : 0;
    const auto base = find_mapping(space, 0, bytes + prefix, Arena::helper);
    if (!base)
        return false;
    const auto address = base + prefix;
    memory::Mapping vdso{};
    if (prefix && (!memory::query({uintptr_t(linux_vdso_start)}, vdso) ||
                   vdso.cache != memory::Cache::write_back || (vdso.physical.value & 4095)))
        return false;

    // Prepare both descriptions and every PTE before publishing either
    // borrowed mapping. A fork can share the kernel-owned immutable frames.
    for (size_t offset = 0; offset < bytes + prefix; offset += 4096) {
        auto* entry = leaf(space, base + offset, true);
        if (!entry || *entry)
            return false;
    }
    auto* region = new_region(address, address + bytes, read);
    if (!region)
        return false;
    if (prefix) {
        auto* code = new_region(base, address, read | execute);
        if (!code) {
            release_region(region);
            return false;
        }
        code->kind = RegionKind::kernel_page;
        *leaf(space, base, false) = vdso.physical.value | present | user | borrowed;
        insert_region(space, *code);
        placed(space, *code, Arena::helper);
        ++space.page_count;
    }
    region->kind = RegionKind::kernel_page;
    for (size_t offset = 0; offset < bytes; offset += 4096) {
        const auto physical =
            offset ? clock::extra_floors_physical() + offset - 4096 : mapping.physical.value;
        *leaf(space, address + offset, false) = physical | present | user | borrowed | nx;
    }
    insert_region(space, *region);
    space.page_count += bytes / 4096;
    placed(space, *region, Arena::helper);
    space.clock_page = address;
    ++space.generation;
    return true;
}

bool install_copy_helper(Space& space) {
    // user_copy.S embeds these limits without relocations in its CPL3 bytes.
    static_assert(bottom == 0x10000 && top == 0x00007ffffffff000ull,
                  "update the checked-copy assembly range checks with the VM ABI");
    Guard guard(space);
    const auto bytes = uintptr_t(user_copy_end) - uintptr_t(user_copy_start);
    if (space.checked_copy || !bytes || bytes > 4096)
        return false;
    const auto address = find_mapping(space, 0, 4096, Arena::helper);
    if (!address)
        return false;
    auto* region = new_region(address, address + 4096, read | execute);
    if (!region)
        return false;
    region->kind = RegionKind::user_helper;
    region->backing->data = reinterpret_cast<const uint8_t*>(user_copy_start);
    region->backing->file_bytes = bytes;
    insert_region(space, *region);
    placed(space, *region, Arena::helper);
    space.checked_copy = address;
    ++space.generation;
    return true;
}

bool recover_copy_fault(const Space& space, uintptr_t& instruction, uint64_t error) {
    // Exact data-access #PF only. Reserved-bit, instruction-fetch, shadow-stack
    // and other error classes must retain their normal fatal/signal paths.
    constexpr uint64_t allowed = 1 | 2 | 4 | 32; // Present, write, user, PKU.
    if (!space.checked_copy || !(error & 4) || (error & ~allowed) ||
        instruction !=
            space.checked_copy + uintptr_t(user_copy_instruction) - uintptr_t(user_copy_start))
        return false;
    instruction = space.checked_copy + uintptr_t(user_copy_recovery) - uintptr_t(user_copy_start);
    return true;
}

uintptr_t robust_unlock_helper(const Space& space) {
    return space.checked_copy + uintptr_t(user_robust_unlock) - uintptr_t(user_copy_start);
}

bool robust_unlock_committed(const Space& space, uintptr_t ip, uint64_t flags) {
    if (!(flags & 0x40) || !space.checked_copy)
        return false;
    return ip ==
               space.checked_copy + uintptr_t(user_robust_cas_done) - uintptr_t(user_copy_start) ||
           ip == space.checked_copy + uintptr_t(user_robust_clear) - uintptr_t(user_copy_start);
}

FaultResult resolve_fault_result(Space& space, uintptr_t address, uint64_t error) {
    memory::record(memory::Counter::user_faults);
    // Reserved bits, PKU and unsupported exception classes retain their existing
    // architecture-specific signal handling rather than being called backing EOF.
    if (!valid_range(address, 1))
        return FaultResult::unmapped;
    if (!(error & 4) || (error & ~uint64_t(0x17)))
        return FaultResult::protection;
    return populate(space, address, error & 2, error & 16);
}

bool resolve_fault(Space& space, uintptr_t address, uint64_t error) {
    return resolve_fault_result(space, address, error) == FaultResult::resolved;
}

bool executable(Space& space, uintptr_t address) {
    if (!valid_range(address, 1))
        return false;
    Guard guard(space, true);
    const auto* region = space.regions.find(address);
    return region && (region->permissions & execute);
}

bool store_word(Space& space, uintptr_t address, uint32_t value) {
    if ((address & 3) || !valid_range(address, sizeof(value)))
        return false;
    for (;;) {
        if (populate(space, address, true) != FaultResult::resolved)
            return false;
        Guard guard(space, true);
        PageGuard page(space, address);
        const auto* region = space.regions.find(address);
        if (!region || region->kind != RegionKind::ordinary || !(region->permissions & write))
            return false;
        if (!populate_locked(space, address, true))
            continue; // A fork or remap raced the unlocked preparation.
        const auto* entry = leaf(space, address);
        auto* pointer = reinterpret_cast<uint32_t*>(
            reinterpret_cast<uint8_t*>(table(*entry & address_mask)) + (address & 4095));
        __atomic_store_n(pointer, value, __ATOMIC_RELEASE);
        return true;
    }
}

bool exchange_futex_word(Space& space, const FutexKey& key, uint64_t& expected,
                         uint64_t replacement, const FutexTransition* transition) {
    const auto address = key.address;
    if ((address & (key.wide ? 7 : 3)) || key.space != &space ||
        __atomic_load_n(&key.invalidated, __ATOMIC_ACQUIRE))
        return false;
    for (;;) {
        if (populate(space, address, true) != FaultResult::resolved)
            return false;
        bool exchanged;
        {
            Guard guard(space, true);
            PageGuard page(space, address);
            const auto* region = space.regions.find(address);
            if (!region || region->kind != RegionKind::ordinary || !(region->permissions & write) ||
                (key.object && (region->backing->shared != key.object ||
                                region->offset + address - region->begin != key.offset)) ||
                __atomic_load_n(&key.invalidated, __ATOMIC_ACQUIRE))
                return false;
            if (!populate_locked(space, address, true))
                continue;
            const auto* entry = leaf(space, address);
            auto* word = reinterpret_cast<uint64_t*>(
                reinterpret_cast<uint8_t*>(table(*entry & address_mask)) + (address & 4095));
            // Publish scheduler ownership before preemption or user return.
            // The callback cannot fault, allocate, or reenter the VM.
            if (transition)
                preempt::disable();
            auto exchange = [&] {
                if (transition && transition->allowed && !transition->allowed(transition->context))
                    return false;
                if (!key.wide) {
                    // Robust list and wake-op words occupy exactly 32 bits.
                    // Never touch the neighboring word of a packed semaphore.
                    auto value = uint32_t(expected);
                    const bool success = __atomic_compare_exchange_n(
                        reinterpret_cast<uint32_t*>(word), &value, uint32_t(replacement), false,
                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                    expected = value;
                    if (transition && transition->committed && success)
                        transition->committed(transition->context);
                    return success;
                }
                const bool success = __atomic_compare_exchange_n(
                    word, &expected, replacement, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                if (transition && transition->committed && success)
                    transition->committed(transition->context);
                return success;
            };
            if (transition && transition->interlock) {
                LockedIrq serialize(*transition->interlock);
                if (transition->second) {
                    LockedIrq pair(*transition->second);
                    exchanged = exchange();
                } else {
                    exchanged = exchange();
                }
            } else
                exchanged = exchange();
        }
        if (transition)
            preempt::enable();
        return exchanged;
    }
}

size_t mapped_bytes(Space& space) {
    Guard guard(space, true);
    return space.regions.bytes();
}

bool load_word(Space& space, uintptr_t address, uint32_t& value) {
    if ((address & 3) || !valid_range(address, 4))
        return false;
    // Page-table ancestors remain allocated for this space's lifetime. A
    // removed leaf's frame cannot be reclaimed until this IRQ-masked reader
    // acknowledges the targeted shootdown, after the four-byte load ends.
    x86::IrqGuard guard;
    if (x86::current_cpu().user_space != &space)
        return false;
    const auto mapping = pmd::translation(space.root, address);
    if (!(mapping & present) || (mapping & borrowed))
        return false;
    auto* pointer = reinterpret_cast<uint32_t*>(
        reinterpret_cast<uint8_t*>(table(mapping & address_mask)) + (address & 4095));
    value = __atomic_load_n(pointer, __ATOMIC_ACQUIRE);
    return true;
}

namespace {
ResidentPin* pin_resident(Space& space, uintptr_t address) {
    const auto page = address & ~uintptr_t(4095);
    ResidentPin* prepared = nullptr;
    for (;;) {
        ResidentPin* result = nullptr;
        {
            LockedIrq lock(space.resident_pin_lock);
            if (auto* node = space.resident_pins.find(page)) {
                result = static_cast<ResidentPin*>(node->object);
                if (result->references == UINT32_MAX)
                    debug::panic("vm-pin", "resident pin overflow");
                ++result->references;
            } else if (prepared) {
                result = prepared;
                prepared = nullptr;
                retain_space(space);
                (void)space.resident_pins.insert(result->index, page, result);
            }
        }
        if (result) {
            memory::deallocate(prepared);
            return result;
        }
        auto* storage = memory::allocate(sizeof(ResidentPin));
        if (!storage)
            return nullptr;
        prepared = new (storage) ResidentPin{&space, {}};
    }
}

void unpin_resident(ResidentPin* pin) {
    if (!pin)
        return;
    auto& space = *pin->space;
    {
        LockedIrq lock(space.resident_pin_lock);
        if (--pin->references)
            return;
        (void)space.resident_pins.remove(pin->index);
    }
    memory::deallocate(pin);
    release_space(space); // Last reference may retire VM backing; never under the pin lock.
}
}

bool resident_pinned(Space& space, uintptr_t address) {
    LockedIrq lock(space.resident_pin_lock);
    return space.resident_pins.find(address & ~uintptr_t(4095)) != nullptr;
}

bool acquire_futex_key(Space& space, uintptr_t address, bool private_key, FutexKey& key,
                       uint64_t& value, bool wide) {
    key = {};
    if ((address & (wide ? 7 : 3)) || !valid_range(address, wide ? 8 : 4))
        return false;
    for (;;) {
        // Treat this as a hint only. A concurrent split can retire a PMD's
        // deposit index entry, so never consult leaf() before taking topology.
        if (!(pmd::translation(space.root, address) & present) &&
            populate(space, address, false) != FaultResult::resolved)
            return false;
        Guard guard(space, true);
        PageGuard page(space, address);
        const auto* region = space.regions.find(address);
        const auto* entry = leaf(space, address);
        if (!region || !(region->permissions & read))
            return false;
        if (!entry || !(*entry & present))
            continue;
        if (!populate_locked(space, address, false))
            return false;
        if (region->kind != RegionKind::ordinary || !(region->permissions & read) ||
            (region->backing->file_source && !private_key))
            return false;
        const auto mapping = *leaf(space, address);
        const auto physical = mapping & address_mask;
        const auto* word = reinterpret_cast<const uint32_t*>(
            reinterpret_cast<const uint8_t*>(table(physical)) + (address & 4095));
        value = wide ? __atomic_load_n(reinterpret_cast<const uint64_t*>(word), __ATOMIC_ACQUIRE)
                     : __atomic_load_n(word, __ATOMIC_ACQUIRE);
        key.resident_pin = pin_resident(space, address);
        if (!key.resident_pin)
            return false;
        if (!temporary_frame_pin(physical)) {
            unpin_resident(key.resident_pin);
            key = {};
            continue; // Let the waiting VM writer finish before another admission attempt.
        }
        key.frame = physical;
        // Shared keys retain their object directly below, without extending a
        // vanished mapping's writable/seal lease. Private source keys retain origin.
        key.pinned_backing = region->backing->shared ? nullptr : region->backing;
        if (key.pinned_backing)
            retain_backing(*key.pinned_backing);
        key.wide = wide;
        key.space = &space;
        key.address = address;
        if (region->backing->shared) {
            auto& object = *region->backing->shared;
            key.offset = region->offset + address - region->begin;
            // A word straddling byte EOF is invalid even within the last mapped page.
            const auto extent = shared_size(object);
            if (key.offset > extent || (wide ? 8u : 4u) > extent - key.offset) {
                release_futex_key(key);
                return false;
            }
            key.object = private_key || region->backing->private_copy ? nullptr : &object;
            key.backing_object = &object;
            key.word = word;
            retain_shared(object);
            LockedIrq guard(object.seal_lock);
            ++object.futex_pins;
            key.next = object.keys;
            if (object.keys)
                object.keys->previous = &key;
            object.keys = &key;
        }
        return true;
    }
}

void release_futex_key(FutexKey& key) {
    if (auto* object = key.backing_object) {
        {
            LockedIrq guard(object->seal_lock);
            if (key.previous)
                key.previous->next = key.next;
            else
                object->keys = key.next;
            if (key.next)
                key.next->previous = key.previous;
            --object->futex_pins;
        }
        release_shared(*object);
    }
    // All subscriptions/monitor access retire before residency or backing does.
    if (key.frame) {
        owned::unpin(key.frame);
    }
    if (key.pinned_backing)
        release_backing(*key.pinned_backing);
    unpin_resident(key.resident_pin);
    key = {};
}

bool load_futex_word(const FutexKey& key, uint64_t& value) {
    if (__atomic_load_n(&key.invalidated, __ATOMIC_ACQUIRE))
        return false;
    if (key.object) {
        value = key.wide
                    ? __atomic_load_n(reinterpret_cast<const uint64_t*>(key.word), __ATOMIC_ACQUIRE)
                    : __atomic_load_n(key.word, __ATOMIC_ACQUIRE);
        return true;
    }
    if (!key.wide) {
        uint32_t narrow;
        if (!load_word(*key.space, key.address, narrow))
            return false;
        value = narrow;
        return true;
    }
    x86::IrqGuard guard;
    if (x86::current_cpu().user_space != key.space)
        return false;
    const auto mapping = pmd::translation(key.space->root, key.address);
    if (!(mapping & present))
        return false;
    const auto* word = reinterpret_cast<const uint64_t*>(
        reinterpret_cast<const uint8_t*>(table(mapping & address_mask)) + (key.address & 4095));
    value = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    return true;
}

#if TUNIX_SELF_TESTS
namespace {
uint64_t root_mapping(uint64_t root, uintptr_t address) {
    return pmd::translation(root, address);
}

// The trusted provider identifies RAM independently of cache attributes. Use
// actual allocated backing for both classifications; never touch real MMIO here.
bool resident_mapping_self_test() {
    auto* space = create_space();
    const auto physical = new_frame();
    if (!space || !physical) {
        if (space)
            release_space(*space);
        if (physical)
            release_frame(physical);
        return false;
    }
    int owner;
    const auto mmio = reserve_device(*space, physical, 4096, memory::Cache::write_back, &owner);
    const auto dma =
        reserve_device(*space, physical, 4096, memory::Cache::write_back, &owner, true);
    bool ok = mmio && dma && !space->resident_pages() && !space->page_count &&
              activate_device(*space, mmio, &owner, false) && space->page_count == 1 &&
              !(root_mapping(space->root, mmio) & writable) && !space->resident_pages() &&
              activate_device(*space, dma, &owner) && space->page_count == 2 &&
              space->resident_pages() == 1 && revoke_device(*space, mmio, &owner) &&
              space->resident_pages() == 1 && !space->mmio_pages &&
              revoke_device(*space, dma, &owner) && !space->page_count && !space->resident_pages();
    const auto second = new_frame();
    if (second) {
        // Reverse physical order to exercise the vector rather than base + offset.
        const uint64_t frames[]{physical > second ? physical : second,
                                physical > second ? second : physical};
        const auto scatter = reserve_device_pages(*space, frames, 2, &owner);
        ok = ok && scatter && !root_mapping(space->root, scatter) &&
             activate_device(*space, scatter, &owner) && space->resident_pages() == 2 &&
             (root_mapping(space->root, scatter) & address_mask) == frames[0] &&
             (root_mapping(space->root, scatter + memory::page_size) & address_mask) == frames[1] &&
             revoke_device(*space, scatter, &owner) && !space->resident_pages() &&
             !root_mapping(space->root, scatter) &&
             !root_mapping(space->root, scatter + memory::page_size);
    } else {
        ok = false;
    }
    release_space(*space);
    if (second)
        release_frame(second);
    release_frame(physical);
    return ok;
}

bool service_mapping_self_test() {
    auto* space = create_space();
    const auto physical = new_frame();
    const auto inert = new_frame();
    if (!space || !physical || !inert) {
        if (space)
            release_space(*space);
        if (physical)
            release_frame(physical);
        if (inert)
            release_frame(inert);
        return false;
    }

    int owner, stranger;
    const auto address = reserve_service_mapping(*space, physical, 4096, &owner);
    bool ok = address && !activate_service_mapping(*space, address, &stranger, read) &&
              !activate_service_mapping(*space, address, &owner, execute) &&
              activate_service_mapping(*space, address, &owner, read);
    const auto entry = root_mapping(space->root, address);
    ok = ok && (entry & (present | user | borrowed | nx)) == (present | user | borrowed | nx) &&
         !(entry & writable) && !protect(*space, address, 4096, read | write) &&
         !unmap(*space, address, 4096) && space->live_service_mappings == 1 &&
         space->resident_pages() == 1;

    uint32_t value = 0;
    FutexKey key;
    uint64_t observed = 0;
    ok = ok && !copy_from(*space, &value, address, sizeof(value)) &&
         !copy_to(*space, address, &value, sizeof(value));
    const bool keyed = acquire_futex_key(*space, address, false, key, observed);
    ok = ok && !keyed;
    if (keyed)
        release_futex_key(key);

    // Neither a copied VM nor a second owner can inherit a live enrollment.
    table(physical)[0] = 0x12345678; // Live response bytes must not leak to fork.
    auto* child = fork_space(*space);
    const auto closed = child ? root_mapping(child->root, address) : 0;
    ok = ok && child && child->regions.find(address) &&
         (closed & (present | user | nx)) == (present | user | nx) &&
         !(closed & (writable | borrowed | cow)) && (closed & address_mask) != physical &&
         !table(closed & address_mask)[0] && !child->live_service_mappings &&
         child->resident_pages() == 1 && child->service_bytes == 4096 &&
         child->service_reservations == 1 &&
         !activate_service_mapping(*child, address, &owner, read) &&
         !activate_service_mapping(*child, address, nullptr, read) &&
         !revoke_service_mapping(*child, address, nullptr) &&
         !copy_from(*child, &value, address, sizeof(value));
    if (child) {
        auto* grandchild = fork_space(*child);
        const auto again = grandchild ? root_mapping(grandchild->root, address) : 0;
        ok = ok && again && (again & address_mask) != (closed & address_mask) &&
             !table(again & address_mask)[0];
        if (grandchild)
            release_space(*grandchild);
        release_space(*child);
    }
    const bool live_shared = share_process_space(*space);
    ok = ok && !live_shared;
    if (live_shared) {
        __atomic_sub_fetch(&space->process_owners, 1u, __ATOMIC_ACQ_REL);
        release_space(*space);
    }

    // Retirement is a present-to-present replacement: a stale client pointer
    // still resolves, but no longer aliases the service's live buffer.
    ok = ok && !retire_service_mapping(*space, address, &stranger, inert) &&
         !retire_service_mapping(*space, address, &owner, physical) &&
         !retire_service_mapping(*space, address, &owner, inert + 1) &&
         retire_service_mapping(*space, address, &owner, inert) &&
         !retire_service_mapping(*space, address, &owner, physical) &&
         !space->live_service_mappings;
    const auto retired = root_mapping(space->root, address);
    ok = ok && (retired & address_mask) == inert &&
         (retired & ~address_mask) == (entry & ~address_mask);
    const bool retired_shared = share_process_space(*space);
    ok = ok && retired_shared && space->process_owners == 2;
    if (retired_shared) {
        __atomic_sub_fetch(&space->process_owners, 1u, __ATOMIC_ACQ_REL);
        release_space(*space);
    }
    ok = ok && !revoke_device(*space, address, &owner) &&
         !revoke_service_mapping(*space, address, &stranger) &&
         revoke_service_mapping(*space, address, &owner) && !root_mapping(space->root, address);

    // Reservations made while shared cannot activate until exclusivity returns.
    const auto shared = reserve_service_mapping(*space, physical, 4096, &owner);
    const bool reserved_shared = share_process_space(*space);
    ok = ok && reserved_shared && shared &&
         !activate_service_mapping(*space, shared, &owner, read | write);
    if (reserved_shared) {
        __atomic_sub_fetch(&space->process_owners, 1u, __ATOMIC_ACQ_REL);
        release_space(*space);
    }
    ok = ok && activate_service_mapping(*space, shared, &owner, read | write);
    auto* writable_child = fork_space(*space);
    const auto writable_closed = writable_child ? root_mapping(writable_child->root, shared) : 0;
    ok = ok && (writable_closed & (present | writable | nx)) == (present | writable | nx) &&
         !(writable_closed & (borrowed | cow)) && !table(writable_closed & address_mask)[0];
    if (writable_child && (writable_closed & present)) {
        // Even a malicious child changing its closed request storage cannot
        // feed bytes to the parent or make its own descendant inherit them.
        table(writable_closed & address_mask)[0] = UINT64_MAX;
        auto* descendant = fork_space(*writable_child);
        const auto mapping = descendant ? root_mapping(descendant->root, shared) : 0;
        ok = ok && mapping && !table(mapping & address_mask)[0] && table(physical)[0] == 0x12345678;
        if (descendant)
            release_space(*descendant);
    }
    if (writable_child)
        release_space(*writable_child);
    const auto fork_charge = service_mapping_pages();
    for (size_t budget = 0; budget < 8; ++budget) {
        frame_budget = budget;
        auto* attempt = fork_space(*space);
        frame_budget = SIZE_MAX;
        if (attempt)
            release_space(*attempt);
        ok = ok && root_mapping(space->root, shared) && space->live_service_mappings == 1 &&
             table(physical)[0] == 0x12345678 && service_mapping_pages() == fork_charge;
    }
    frame_budget = 0;
    const bool failed_close = close_service_mapping(*space, shared, &owner);
    frame_budget = SIZE_MAX;
    ok = ok && !failed_close && (root_mapping(space->root, shared) & address_mask) == physical &&
         space->live_service_mappings == 1 && close_service_mapping(*space, shared, &owner) &&
         !space->live_service_mappings && !close_service_mapping(*space, shared, &owner) &&
         !revoke_service_mapping(*space, shared, &owner);
    const auto closed_owned = root_mapping(space->root, shared);
    ok = ok && !(closed_owned & borrowed) && (closed_owned & writable) &&
         !table(closed_owned & address_mask)[0];

    const auto prepared = reserve_service_mapping(*space, physical, 4096, &owner);
    frame_budget = 0;
    const bool prepare_oom = prepare_service_mapping_close(*space, prepared, &owner);
    frame_budget = SIZE_MAX;
    ok = ok && prepared && !prepare_oom &&
         !prepare_service_mapping_close(*space, prepared, &stranger) &&
         prepare_service_mapping_close(*space, prepared, &owner) &&
         activate_service_mapping(*space, prepared, &owner, read);
    // No allocation is permitted once authority withdrawal has begun.
    frame_budget = metadata_budget = 0;
    const bool prepared_close = close_service_mapping(*space, prepared, &owner);
    frame_budget = metadata_budget = SIZE_MAX;
    ok = ok && prepared_close && !space->live_service_mappings;

    // Scatter backing follows the supplied order even when frames run
    // backwards in RAM. Closing must sever both live physical aliases.
    const uint64_t frames[]{physical > inert ? physical : inert,
                            physical > inert ? inert : physical};
    const auto scatter = reserve_service_pages(*space, frames, 2, &owner);
    ok = ok && scatter && prepare_service_mapping_close(*space, scatter, &owner) &&
         activate_service_mapping(*space, scatter, &owner, read | write) &&
         (root_mapping(space->root, scatter) & address_mask) == frames[0] &&
         (root_mapping(space->root, scatter + 4096) & address_mask) == frames[1] &&
         !retire_service_mapping(*space, scatter, &owner, frames[1]) &&
         close_service_mapping(*space, scatter, &owner) &&
         !(root_mapping(space->root, scatter) & borrowed) &&
         !(root_mapping(space->root, scatter + 4096) & borrowed);

    const auto payload = reserve_service_pages(*space, frames, 2, &owner);
    unsigned char pattern[] = {19, 43}, returned[2]{};
    ok = ok && payload && activate_service_buffer(*space, payload, &owner) &&
         copy_to(*space, payload + 4095, pattern, 2) &&
         copy_from(*space, returned, payload + 4095, 2) && returned[0] == 19 && returned[1] == 43 &&
         !copy_from(*space, returned, scatter, 1) &&
         revoke_service_mapping(*space, payload, &owner);

    // Closing stream mappings must be allocation-free and preserve each
    // leaf's protection even after compacting adjacent history. Four VAs
    // represent just two resident frames, each private again on fork.
    const auto before = space->resident_pages();
    uintptr_t streams[2]{};
    ok = ok && prepare_stream_close(*space);
    for (unsigned i = 0; i < 2 && ok; ++i) {
        streams[i] = reserve_stream_pages(*space, frames, 2, &owner);
        ok = streams[i] &&
             activate_service_mapping(*space, streams[i], &owner, i ? read | write : read);
    }
    frame_budget = metadata_budget = 0;
    ok = ok && space->resident_pages() == before + 4 &&
         close_stream_mappings(*space, streams, 2, &owner);
    frame_budget = metadata_budget = SIZE_MAX;
    ok = ok && !space->mmio_pages && space->resident_pages() == before + 2;
    if (ok) {
        table(space->stream_sink[1])[0] = UINT64_MAX;
        auto* copy = fork_space(*space);
        ok = copy && !copy->mmio_pages && copy->resident_pages() == before + 2;
        for (unsigned i = 0; ok && i < 2; ++i) {
            const auto sink = copy->stream_sink[i];
            const auto pte = root_mapping(copy->root, streams[i]);
            ok = sink && sink != space->stream_sink[i] && !table(sink)[0] &&
                 (pte & address_mask) == sink && bool(pte & writable) == bool(i) &&
                 copy->stream_aliases[i] == 2;
        }
        if (copy)
            release_space(*copy);
    }

    release_space(*space);
    release_frame(physical);
    release_frame(inert);
    return ok;
}

bool service_mapping_capacity_self_test() {
    constexpr size_t page = memory::page_size;
    constexpr size_t large_pages = 513;
    constexpr size_t reservations = 8200;
    const auto initial = service_mapping_pages();
    const auto system_limit = service_limit(tuning::service_mapping_system_limit);
    const auto space_limit = service_limit(tuning::service_mapping_space_limit);
    const auto available = initial <= system_limit ? system_limit - initial : 0;
    const bool large_test = large_pages <= available && large_pages <= space_limit;
    const size_t backing_pages = large_test ? large_pages : 2;
    auto* space = create_space();
    const auto physical = memory::pages.allocate(backing_pages);
    if (!space || !physical) {
        if (space)
            release_space(*space);
        if (physical)
            memory::pages.release(physical, backing_pages);
        return false;
    }

    auto set_limit = [](const char* name, size_t value) {
        tunix_sysctl_request request{};
        request.operation = TU_SYSCTL_WRITE;
        request.version = TUNIX_SYSCTL_VERSION;
        request.bytes = sizeof(request);
        request.value = value;
        for (size_t i = 0; name[i]; ++i)
            request.name[i] = name[i];
        return !tuning::control(request);
    };
    constexpr auto local = "vm.service_mapping_space_limit";
    constexpr auto global = "vm.service_mapping_system_limit";
    const auto saved_local = tuning::get(tuning::service_mapping_space_limit);
    const auto saved_global = tuning::get(tuning::service_mapping_system_limit);
    int owner = 0;
    const auto limit_test = set_limit(local, 2) && set_limit(global, initial + 2);
    frame_budget = 1; // Fail after the charge and part of the page-table preparation.
    const auto allocation_failure = reserve_service_mapping(*space, physical, 2 * page, &owner);
    frame_budget = SIZE_MAX;
    const bool rolled_back = !allocation_failure && service_mapping_pages() == initial &&
                             !space->service_reservations && !space->service_bytes;
    const auto address = reserve_service_mapping(*space, physical, 2 * page, &owner);
    bool ok = limit_test && rolled_back && address && service_mapping_pages() == initial + 2 &&
              !reserve_service_mapping(*space, physical, page, &owner) &&
              activate_service_mapping(*space, address, &owner, read);
    auto* refused = fork_space(*space);
    ok = ok && !refused && service_mapping_pages() == initial + 2;
    if (refused)
        release_space(*refused);
    const bool tuned_global = set_limit(global, initial + 4);
    const bool tuned_local = set_limit(local, 1);
    auto* child = fork_space(*space);
    ok = ok && tuned_global && tuned_local && child && child->service_bytes == 2 * page &&
         service_mapping_pages() == initial + 4 &&
         !reserve_service_mapping(*child, physical, page, &owner);
    if (child)
        release_space(*child);
    ok = ok && service_mapping_pages() == initial + 2 &&
         revoke_service_mapping(*space, address, &owner) && service_mapping_pages() == initial;
    const bool restored_local = set_limit(local, saved_local);
    const bool restored_global = set_limit(global, saved_global);
    ok = ok && restored_local && restored_global;

    if (ok && large_test) {
        const auto large = reserve_service_mapping(*space, physical, large_pages * page, &owner);
        ok = large && activate_service_mapping(*space, large, &owner, read) &&
             close_service_mapping(*space, large, &owner) &&
             service_mapping_pages() == initial + large_pages;
        const auto last = large ? root_mapping(space->root, large + (large_pages - 1) * page) : 0;
        ok = ok && (last & present) && !(last & borrowed) && !table(last & address_mask)[0];
        const auto device = reserve_device(*space, physical, large_pages * page,
                                           memory::Cache::write_back, &owner, true);
        ok = ok && device && activate_device(*space, device, &owner) &&
             revoke_device(*space, device, &owner) &&
             service_mapping_pages() == initial + large_pages;
    }

    // Reserve aliases of the same trusted backing to test topology growth
    // without allocating nearly 100 MiB of unused live data in every boot.
    const auto sample_pages = large_pages + 3 * reservations;
    const bool room = sample_pages <= available && sample_pages <= space_limit;
    if (ok && room) {
        size_t count = 0;
        while (count < reservations && reserve_service_mapping(*space, physical, 3 * page, &owner))
            ++count;
        ok = count == reservations && space->service_reservations == reservations + 1 &&
             space->service_bytes == sample_pages * page &&
             service_mapping_pages() == initial + sample_pages;
    }
    release_space(*space);
    memory::pages.release(physical, backing_pages);
    ok = ok && service_mapping_pages() == initial;
    if (ok && room)
        console::printf(
            "user-vm: service mappings exceeded 8192 regions and 64 MiB; charge reclaimed\n");
    return ok;
}

bool isolation_self_test() {
    auto* space = create_space();
    if (!space)
        return false;
    uint64_t cr4;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    const auto code = root_mapping(space->user_root, uintptr_t(entry_text_start));
    const auto data = root_mapping(space->user_root, uintptr_t(entry_data_start));
    bool ok = (cr4 & ((1ull << 20) | (1ull << 21))) == ((1ull << 20) | (1ull << 21)) &&
              (code & present) && !(code & (user | writable | nx)) &&
              (data & (present | writable | nx)) == (present | writable | nx) && !(data & user) &&
              !root_mapping(space->user_root, uintptr_t(memory::direct_base + space->root)) &&
              !root_mapping(space->user_root, uintptr_t(&isolation_self_test)) &&
              !root_mapping(space->user_root, uintptr_t(&space));
    for (unsigned i = 0; i < smp::online_count(); ++i) {
        auto& cpu = x86::cpu_at({i});
        ok = ok && !root_mapping(space->user_root, uintptr_t(&cpu.user_space)) &&
             !root_mapping(space->user_root, cpu.entry.guard()) &&
             !root_mapping(space->user_root, cpu.emergency[0].guard());
    }
    release_space(*space);
    return ok;
}

#include "user_pmd_tests.hpp"

bool source_fault_revalidation_self_test() {
    constexpr uintptr_t address = 0x7000000;
    static const uint8_t bytes[4096] = {0x71};
    auto* space = create_space();
    if (!space)
        return false;
    vfs::Image image(bytes, bytes + sizeof(bytes));
    if (!map_image(*space, address, 4096, read, image, 0, sizeof(bytes), 0)) {
        release_space(*space);
        return false;
    }
    thread::Completion prepared, resume;
    fault_prepared = &prepared;
    fault_resume = &resume;

    struct Job {
        Space* space;
        uint8_t value = 0;
        bool result = false;
    } job{space};

    auto* worker = thread::create(
        [](void* pointer) {
            auto& job = *static_cast<Job*>(pointer);
            job.result = copy_from(*job.space, &job.value, address, sizeof(job.value));
        },
        &job, {smp::online_count() > 1 ? 1u : 0u});
    if (!worker) {
        fault_prepared = fault_resume = nullptr;
        release_space(*space);
        return false;
    }
    bool ok = prepared.wait() == thread::WaitResult::ready;
    const uint8_t replacement = 0x39;
    ok = ok && unmap(*space, address, 4096) &&
         map_anonymous(*space, address, 4096, read | write) == address &&
         copy_to(*space, address, &replacement, sizeof(replacement));
    resume.signal();
    ok = thread::join(*worker) == thread::WaitResult::ready && ok;
    ok = thread::reap(*worker) && ok;
    fault_prepared = fault_resume = nullptr;
    ok = ok && job.result && job.value == replacement && space->page_count == 1;
    release_space(*space);
    return ok;
}

bool demand_self_test() {
    auto* space = create_space();
    constexpr uintptr_t base = 0x100000000;
    constexpr size_t bytes = 1ull << 40;
    if (!space || map_anonymous(*space, base, bytes, read | write) != base || space->page_count)
        return false;
    // No public key-assignment API yet. Exercise metadata/PTE propagation with
    // an inactive synthetic space, so this does not change a running task's rights.
    space->regions.find(base)->protection_key = 7;
    auto* child = fork_space(*space);
    if (!child || child->regions.find(base)->protection_key != 7 || child->page_count ||
        !protect(*space, base, bytes, read) || !protect(*space, base, bytes, read | write))
        return false;
    uint32_t word = 99;
    // No table/frame allocation during mmap; each fault preparation failure
    // must leave the reservation usable, with no partially published data page.
    for (size_t budget = 0; budget < 4; ++budget) {
        frame_budget = budget;
        const bool ok = copy_from(*space, &word, base, sizeof(word));
        frame_budget = SIZE_MAX;
        if (ok)
            break; // Earlier attempts may have installed reusable empty ancestors.
        if (space->page_count || word != 99)
            return false;
    }
    if (!copy_from(*space, &word, base, sizeof(word)) || word || space->page_count != 1 ||
        ((*leaf(*space, base) >> 59) & 15) != 7)
        return false;
    auto* resident = fork_space(*space);
    word = 42;
    if (!resident || !copy_to(*resident, base, &word, sizeof(word)) ||
        ((*leaf(*resident, base) >> 59) & 15) != 7 ||
        resident->regions.find(base)->protection_key != 7)
        return false;
    release_space(*resident);
    if (!copy_to(*child, base, &word, sizeof(word)) ||
        !copy_from(*space, &word, base, sizeof(word)) || word || !protect(*space, base, 4096, 0) ||
        resolve_fault(*space, base, 4) || resolve_fault(*space, base + 4096, 20) ||
        !unmap(*space, base, bytes) || space->page_count || space->regions.count())
        return false;
    // Churn reuses the freed frontier and its published ancestors, without
    // exposing data or protection keys from the preceding mapping incarnation.
    const auto start = space->layout[Arena::mapping].start;
    for (unsigned i = 0; i < 32; ++i) {
        const auto reused = map_anonymous(*space, 0, 4096, read | write);
        word = 99;
        if (reused != start || !copy_from(*space, &word, reused, sizeof(word)) || word ||
            ((*leaf(*space, reused) >> 59) & 15))
            return false;
        word = i + 1;
        if (!copy_to(*space, reused, &word, sizeof(word)) || !unmap(*space, reused, 4096))
            return false;
    }
    release_space(*space);
    release_space(*child);
    return true;
}

bool shared_uid_accounting_self_test() {
    constexpr uint32_t first_uid = 10000;
    SharedObject* objects[96]{};
    long error = 0;
    size_t before_accounts, before_pages;
    size_t before_objects;
    {
        LockedIrq guard(shared_budget_lock);
        before_accounts = shared_charges.count();
        before_pages = shared_pages;
        before_objects = shared_objects;
    }
    // Fail both before an account exists and after its reservation is made.
    bool ok = true;
    for (size_t budget = 0; budget < 2; ++budget) {
        metadata_budget = budget;
        auto* failed = create_shared(4096, first_uid, error);
        metadata_budget = SIZE_MAX;
        ok &= !failed && error == -TU_ENOMEM;
        if (failed)
            release_shared(*failed);
    }
    for (uint32_t i = 0; ok && i < sizeof(objects) / sizeof(objects[0]); ++i) {
        objects[i] = create_shared(4096, first_uid + i, error);
        ok = objects[i] && !error;
    }
    // A second reservation shares the account and keeps it alive on release
    // of the first object. Growth and shrink update that same account.
    auto* second = create_shared(4096, first_uid, error);
    ok &= second && objects[0] && second->charge == objects[0]->charge;
    if (second) {
        if (objects[0]) {
            release_shared(*objects[0]);
            objects[0] = nullptr;
        }
        ok &= !resize_shared(*second, 8192) && !resize_shared(*second, 0);
        release_shared(*second);
    }
    for (auto* object : objects)
        if (object)
            release_shared(*object);
    LockedIrq guard(shared_budget_lock);
    return ok && shared_charges.count() == before_accounts && shared_pages == before_pages &&
           shared_objects == before_objects;
}

bool shared_resize_transaction_self_test() {
    long error;
    auto* object = create_shared(12288, 0, error);
    auto* space = create_space();
    if (!object || !space) {
        if (object)
            release_shared(*object);
        if (space)
            release_space(*space);
        return false;
    }
    const auto address =
        map_shared(*space, 0, 32768, read | write, *object, 0, read | write, nullptr, true);
    uint64_t value = 0xfeed1234;
    bool ok = address > 0 && copy_to(*space, uintptr_t(address) + 8192, &value, sizeof(value));
    if (ok) {
        metadata_budget = 0;
        const auto result = resize_shared(*object, 4096);
        metadata_budget = SIZE_MAX;
        uint64_t observed = 0;
        ok = result == -TU_ENOMEM && shared_size(*object) == 12288 && !object->resizing &&
             !space->resize_blocks &&
             copy_from(*space, &observed, uintptr_t(address) + 8192, sizeof(observed)) &&
             observed == value;
    }
    const auto available = wired_limit(tuning::wired_shm_uid_limit) - object->charge->pages;
    auto* quota = create_shared((available - wired_object_pages) * 4096, 0, error);
    ok = ok && quota && resize_shared(*object, 16384) == -TU_ENOSPC &&
         shared_size(*object) == 12288 && !object->resizing && !space->resize_blocks;
    if (quota)
        release_shared(*quota);
    const auto visits = resize_space_visits, removals = resize_leaf_removals,
               flushes = resize_shootdowns;
    ok = ok && !resize_shared(*object, 4096) &&
         resolve_fault_result(*space, uintptr_t(address) + 8192, 4) == FaultResult::backing_eof &&
         resize_space_visits == visits + 1 && resize_leaf_removals == removals + 1 &&
         resize_shootdowns == flushes + 1;
    frame_budget = 0;
    const auto grown = resize_shared(*object, 32768);
    frame_budget = SIZE_MAX;
    value = UINT64_MAX;
    ok = ok && !grown && copy_from(*space, &value, uintptr_t(address) + 8192, sizeof(value)) &&
         !value;
    release_space(*space);
    release_shared(*object);
    return ok;
}

bool shared_fault_result_self_test() {
    long error;
    auto* object = create_shared(4096, 0, error);
    auto* space = create_space();
    if (!object || !space) {
        if (object)
            release_shared(*object);
        if (space)
            release_space(*space);
        return false;
    }
    const auto address = map_shared(*space, 0, 4096, read, *object, 0, read);
    bool ok = address > 0;
    if (ok) {
        ok = resolve_fault_result(*space, uintptr_t(address), 6) == FaultResult::protection;
        frame_budget = 0;
        ok = ok &&
             resolve_fault_result(*space, uintptr_t(address), 4) == FaultResult::backing_allocation;
        frame_budget = SIZE_MAX;
        // Synthetic EOF on an unpopulated mapping qualifies the result plumbing
        // before beyond-EOF mapping admission and live resize are enabled.
        object->bytes = 0;
        ok = ok && resolve_fault_result(*space, uintptr_t(address), 4) == FaultResult::backing_eof;
        uint32_t value;
        ok = ok && !copy_from(*space, &value, uintptr_t(address), sizeof(value));
        object->bytes = 4096;
        ok = ok && resolve_fault_result(*space, uintptr_t(address), 4) == FaultResult::resolved;
        const auto identity = shared_identity(*object);
        ok = ok && !unmap_shared_if(*space, address, 4096, identity + 1) &&
             unmap_shared_if(*space, address, 4096, identity) &&
             map_anonymous(*space, address, 4096, read | write) == uintptr_t(address) &&
             !unmap_shared_if(*space, address, 4096, identity);
        value = 0x12345678;
        ok = ok && copy_to(*space, address, &value, sizeof(value));
    }
    release_space(*space);
    release_shared(*object);
    return ok;
}

bool shared_mapping_index_self_test() {
    long error;
    auto* object = create_shared(3 * 4096, 0, error);
    auto* space = create_space();
    if (!object || !space) {
        if (object)
            release_shared(*object);
        if (space)
            release_space(*space);
        return false;
    }
    const auto address = map_shared(*space, 0, 3 * 4096, read | write, *object, 0, read | write);
    bool ok = address > 0 && object->mapping_records == 1 && object->spaces.find(uintptr_t(space));
    if (ok) {
        bool pinned;
        {
            LockedIrq guard(object->seal_lock);
            pinned = try_retain_mapped_space(*space);
        }
        ok = pinned && space->references == 2;
        if (pinned)
            release_space(*space);
        {
            SharedMappingSnapshot snapshot;
            ok = ok && snapshot.capture(*object) && snapshot.count() == 1 &&
                 &snapshot[0] == space && space->references == 2;
        }
        ok = ok && space->references == 1;
        {
            SharedMappingSnapshot failed_snapshot;
            metadata_budget = 0;
            const bool captured = failed_snapshot.capture(*object);
            metadata_budget = SIZE_MAX;
            ok = ok && !captured && space->references == 1;
        }
        // A failed second split allocation must retire its first reservation.
        metadata_budget = 1;
        const auto failed = protect(*space, uintptr_t(address) + 4096, 4096, read);
        metadata_budget = SIZE_MAX;
        ok = ok && !failed && object->mapping_records == 1 && space->regions.count() == 1;
        ok = ok && protect(*space, uintptr_t(address) + 4096, 4096, read) &&
             object->mapping_records == 3;
        auto* child = fork_space(*space);
        ok = ok && child && object->mapping_records == 6;
        if (child)
            release_space(*child);
        ok = ok && object->mapping_records == 3 &&
             protect(*space, uintptr_t(address), 3 * 4096, read | write) &&
             object->mapping_records == 1;
    }
    release_space(*space);
    ok = ok && !object->mapping_records && !object->spaces.count();
    release_shared(*object);
    return ok;
}

// Model frame-array retirement independently of resize admission. The key must
// keep reading its original frame after both mapping and object frame pins go.
bool shared_alias_pin_self_test() {
    long error;
    auto* object = create_shared(4096, 0, error);
    auto* space = create_space();
    if (!object || !space) {
        if (object)
            release_shared(*object);
        if (space)
            release_space(*space);
        return false;
    }
    const auto address = map_shared(*space, 0, 4096, read | write, *object, 0, read | write);
    const uint64_t expected = 0x123456789abcdef0ull;
    FutexKey narrow{}, wide{};
    uint64_t observed = 0;
    bool ok = address > 0 && copy_to(*space, uintptr_t(address), &expected, sizeof(expected)) &&
              acquire_futex_key(*space, uintptr_t(address), false, narrow, observed) &&
              observed == uint32_t(expected) &&
              acquire_futex_key(*space, uintptr_t(address), false, wide, observed, true) &&
              observed == expected;
    if (ok) {
        ok = unmap(*space, uintptr_t(address), 4096);
        if (ok) {
            SharedPage* retired = nullptr;
            object->domain(0).detach_from(0, retired);
            release_shared_pages(retired);
            ok = load_futex_word(narrow, observed) && observed == uint32_t(expected) &&
                 load_futex_word(wide, observed) && observed == expected && object->futex_pins == 2;
            // Reuse the object offset with a new zero-filled frame, while the
            // old keys still own their original, nonfaulting word aliases.
            const auto replacement =
                map_shared(*space, 0, 4096, read | write, *object, 0, read | write);
            uint64_t zero = UINT64_MAX;
            ok = ok && replacement > 0 &&
                 copy_from(*space, &zero, uintptr_t(replacement), sizeof(zero)) && !zero &&
                 load_futex_word(wide, observed) && observed == expected;
        }
    }
    ok = ok && !resize_shared(*object, 0) && !resize_shared(*object, 4096) &&
         !load_futex_word(narrow, observed) && !load_futex_word(wide, observed);
    release_futex_key(narrow);
    release_futex_key(wide);
    release_space(*space);
    ok = ok && !object->futex_pins && !resize_shared(*object, 0);
    release_shared(*object);
    return ok;
}

bool shadow_memory_self_test() {
    auto* space = create_space();
    if (!space)
        return false;
    for (size_t budget = 0; budget < shadow_initial_bytes / 4096; ++budget) {
        frame_budget = budget;
        const auto base = map_shadow_stack(*space);
        frame_budget = SIZE_MAX;
        if (base || space->page_count || space->regions.count())
            return false;
    }
    const auto base = map_shadow_stack(*space);
    if (!base || space->page_count != shadow_initial_bytes / 4096 ||
        protect(*space, base + 4096, 4096, read | write) ||
        unmap(*space, base, shadow_reservation_bytes) || resolve_fault(*space, base, 4) ||
        resolve_fault(*space, base + shadow_reservation_bytes - 1, 4))
        return false;
    const auto first = base + 4096 + shadow_stack_bytes - shadow_initial_bytes;
    // A failed first growth must leave the admitted chain intact and the
    // same next leaf available for retry after reclaim.
    frame_budget = 0;
    const bool grew = populate_shadow_page(*space, base, first - 4096);
    frame_budget = SIZE_MAX;
    if (grew || space->page_count != shadow_initial_bytes / 4096 ||
        resolve_fault(*space, first - 8, 0x46) || populate_shadow_page(*space, base, base) ||
        !populate_shadow_page(*space, base, first - 4096) ||
        populate_shadow_page(*space, base, first - 4096))
        return false;
    uint64_t contents = UINT64_MAX;
    if (!copy_from(*space, &contents, first - 4096, sizeof(contents)) || contents ||
        copy_to(*space, first - 4096, &contents, sizeof(contents)) ||
        store_word(*space, first - 4096, 0))
        return false;
    const auto original = *leaf(*space, first - 4096);
    memory::Mapping alias;
    if ((original & (writable | (1ull << 6))) != (1ull << 6) ||
        !memory::query({memory::direct_base + (original & address_mask)}, alias) ||
        alias.access != memory::Access::read_only)
        return false;
    auto* child = fork_space(*space, base);
    if (!child || (*leaf(*child, first - 4096) & address_mask) == (original & address_mask) ||
        child->regions.find(base)->kind != RegionKind::shadow_stack)
        return false;
    if (!release_shadow_stack(*space, base) || space->page_count || space->regions.count())
        return false;
    release_space(*space);
    release_space(*child);
    return true;
}

bool region_self_test() {
    auto* space = create_space();
    constexpr uintptr_t base = 0x2000000;
    constexpr size_t bytes = 8 * 4096;
    if (!space || !map(*space, base, bytes, read | write)) {
        return false;
    }
    const uint32_t value = 0x11223344;
    if (!copy_to(*space, base + 4 * 4096, &value, sizeof(value))) {
        return false;
    }
    for (size_t budget = 0; budget < 2; ++budget) {
        metadata_budget = budget;
        const auto mapped = map(*space, base + bytes, 4096, read);
        metadata_budget = SIZE_MAX;
        if (mapped || space->regions.count() != 1 || space->page_count != bytes / 4096) {
            return false;
        }
    }
    const auto generation = space->generation;
    const auto pages = space->page_count;
    // Both edits need two splits of the same region. OOM at either reservation
    // must leave topology, permissions, generation, resident data and counts intact.
    for (size_t budget = 0; budget < 2; ++budget) {
        metadata_budget = budget;
        const auto protected_range = protect(*space, base + 4096, 2 * 4096, read);
        metadata_budget = budget;
        const auto unmapped_range = unmap(*space, base + 4096, 2 * 4096);
        metadata_budget = SIZE_MAX;
        if (protected_range || unmapped_range || space->regions.count() != 1 ||
            space->generation != generation || space->page_count != pages ||
            !copy_to(*space, base + 4096, &value, sizeof(value))) {
            return false;
        }
    }
    if (!protect(*space, base + 4096, 2 * 4096, read) || space->regions.count() != 3 ||
        copy_to(*space, base + 4096, &value, sizeof(value)) ||
        !protect(*space, base + 4096, 2 * 4096, read | write) || space->regions.count() != 1 ||
        !unmap(*space, base + 4096, 2 * 4096) || space->regions.count() != 2 ||
        space->regions.find(base + 3 * 4096)->offset != 3 * 4096 ||
        protect(*space, base, bytes, read)) {
        return false;
    }
    // The reservation index, not residual ancestor tables, controls gap reuse.
    if (map_anonymous(*space, base + 4096, 2 * 4096, 0) != base + 4096 ||
        space->regions.count() != 3 || !space->regions.covered(base, base + bytes)) {
        return false;
    }
    for (size_t budget = 0; budget < 3; ++budget) {
        metadata_budget = budget;
        auto* failed = fork_space(*space);
        metadata_budget = SIZE_MAX;
        if (failed) {
            release_space(*failed);
            return false;
        }
    }
    auto* child = fork_space(*space);
    constexpr uintptr_t distant = 1ull << 40;
    if (!child || child->regions.count() != 3 || !map(*space, distant, 4096, read) ||
        !unmap(*space, base, distant + 4096 - base) || space->regions.count() ||
        space->page_count) {
        return false;
    }
    release_space(*space);
    uint32_t observed = 0;
    if (!copy_from(*child, &observed, base + 4 * 4096, sizeof(observed)) || observed != value ||
        child->regions.find(base + 3 * 4096)->offset != 3 * 4096) {
        return false;
    }
    release_space(*child);
    return true;
}
}
#endif

bool main_stack_self_test() {
#if TUNIX_SELF_TESTS
    constexpr uintptr_t high = 0x40000000;
    constexpr uint64_t limit = 8 * 1024 * 1024;
    auto* space = create_space();
    if (!space)
        return false;
    bool ok = true;
    for (size_t budget = 0; budget < 4 && ok; ++budget) {
        metadata_budget = budget;
        const bool created = create_main_stack(*space, high, limit);
        metadata_budget = SIZE_MAX;
        ok = !created && !space->regions.count() && !space->main_stack_top && !space->page_count;
    }
    ok = ok && create_main_stack(*space, high, limit) && !space->page_count &&
         grow_main_stack(*space, high - 2 * 1024 * 1024, limit) && !space->page_count;
    const auto original_low = space->main_stack_low, generation = space->generation;
    for (size_t budget = 0; budget < 2 && ok; ++budget) {
        metadata_budget = budget;
        const bool grown = grow_main_stack(*space, high - 3 * 1024 * 1024, limit);
        metadata_budget = SIZE_MAX;
        ok = !grown && space->main_stack_low == original_low && space->generation == generation;
    }
    uint64_t value = 0x123456789abcdef0, result = 0;
    ok = ok && copy_to(*space, high - 4096, &value, sizeof(value)) && space->page_count == 1 &&
         !grow_main_stack(*space, high - limit - 1, limit) &&
         !protect(*space, space->main_stack_low - 4096, 4096, read | write) &&
         !unmap(*space, space->main_stack_low - 4096, 4096);
    auto* child = ok ? fork_space(*space) : nullptr;
    ok = ok && child && child->main_stack_top == high &&
         grow_main_stack(*child, high - 4 * 1024 * 1024, limit) &&
         child->main_stack_low < space->main_stack_low &&
         copy_from(*child, &result, high - 4096, sizeof(result)) && result == value;
    if (child)
        release_space(*child);
    // An unrelated mapping below the reserved gap must block stack growth.
    ok = ok && map_anonymous(*space, high - limit, 4096, read | write) == high - limit &&
         !grow_main_stack(*space, high - limit + 4096, limit);
    release_space(*space);
    return ok;
#else
    return true;
#endif
}

#include "image_reclaim_tests.hpp"

bool image_mapping_self_test(const vfs::Image& image) {
    // Independent spaces, not a fork: equal PFNs prove clean page sharing rather
    // than merely adding per-process RSS. A later write must break that equality.
    auto* first = create_space();
    auto* second = create_space();
    Space* child = nullptr;
    const auto run = [&] {
        constexpr uintptr_t base = 0x10000000;
        if (!first || !second || image.size() < 8192 ||
            !map_image(*first, base, 4096, read | write, image, 0, 4096, 0) ||
            !map_image(*second, base, 4096, read | write, image, 0, 4096, 0) || first->page_count ||
            second->page_count)
            return false;
        uint8_t a = 0, b = 0;
        if (!copy_from(*first, &a, base, 1) || !copy_from(*second, &b, base, 1) || a != b)
            return false;
        const auto original = *leaf(*first, base) & address_mask;
        if (original != (*leaf(*second, base) & address_mask) || !cached_frame(original) ||
            !(*leaf(*first, base) & cow) || (*leaf(*first, base) & writable) ||
            !protect(*first, base, 4096, 0) || !protect(*first, base, 4096, read | write) ||
            (*leaf(*first, base) & writable))
            return false;
        a ^= 0xff;
        if (!copy_to(*first, base, &a, 1) || (*leaf(*first, base) & address_mask) == original ||
            !copy_from(*second, &b, base, 1) || a == b)
            return false;
        child = fork_space(*second);
        if (!child || !copy_to(*child, base, &a, 1) || !copy_from(*second, &b, base, 1) || a == b)
            return false;
        // Split, trim and fault the remaining page with its retained source offset.
        if (!map_image(*first, base + 8192, 8192, read, image, 0, 8192, 0) ||
            !unmap(*first, base + 8192, 4096) || !copy_from(*first, &a, base + 12288, 1) ||
            image.read(4096, &b, 1) || a != b)
            return false;
        // Hide both segment prefix and its partial file tail; all BSS stays zero.
        if (!map_image(*second, base + 8192, 8192, read | write, image, 123, 4111, 123) ||
            !copy_from(*second, &a, base + 8192, 1) || a ||
            !copy_from(*second, &a, base + 8192 + 4234, 1) || a ||
            !copy_from(*second, &a, base + 8192 + 8191, 1) || a ||
            !copy_from(*second, &a, base + 8192 + 123, 1) || image.read(123, &b, 1) || a != b)
            return false;
        return true;
    };
    const bool result = run();
    if (child)
        release_space(*child);
    if (first)
        release_space(*first);
    if (second)
        release_space(*second);
    return result && image_reclaim_self_test(image);
}

#if TUNIX_SELF_TESTS
bool library_mapping_self_test() {
    using namespace tunix::loader;
    // Synthetic immutable ET_DYN: RX header/code, an inaccessible page gap,
    // and a partial RW segment with a BSS page. No source cache survives this test.
    auto* bytes = static_cast<uint8_t*>(memory::allocate(8192));
    if (!bytes)
        return false;
    for (size_t i = 0; i < 8192; ++i)
        bytes[i] = 0;
    auto& elf = *reinterpret_cast<Elf*>(bytes);
    elf.ident[0] = 0x7f;
    elf.ident[1] = 'E';
    elf.ident[2] = 'L';
    elf.ident[3] = 'F';
    elf.ident[4] = 2;
    elf.ident[5] = 1;
    elf.ident[6] = 1;
    elf.type = 3;
    elf.machine = 62;
    elf.version = 1;
    elf.ehsize = sizeof(Elf);
    elf.phentsize = sizeof(Phdr);
    elf.phnum = 3;
    elf.phoff = 64;
    auto* headers = reinterpret_cast<Phdr*>(bytes + 64);
    headers[0] = {1, 5, 0, 0, 0, 4096, 4096, 4096};
    headers[1] = {1, 6, 4096, 8192, 0, 10, 8192, 4096};
    headers[2] = {0x6474e553, 4, 512, 512, 0, 32, 32, 8};
    const uint32_t property[]{4, 16, 5, 0x00554e47, 0xc0000002, 4, 2, 0};
    copy(bytes + 512, property, sizeof(property));
    bytes[4096] = 0x45;
    bytes[4106] = 0xff; // Outside p_filesz: must not appear in the mapped tail.
    vfs::Image image(bytes, bytes + 8192);
    bool completed = false, okay = true;
    for (size_t budget = 0; budget < 32 && !completed && okay; ++budget) {
        auto* space = create_space();
        if (!space) {
            okay = false;
            break;
        }
        metadata_budget = budget;
        const auto result = map_library(*space, image);
        metadata_budget = SIZE_MAX;
        if (result < 0) {
            okay =
                result == -TU_ENOMEM && !space->regions.lower_bound(bottom) && !space->page_count;
        } else {
            const auto base = uintptr_t(result);
            uint8_t value = 0xff;
            okay = !space->page_count && !copy_from(*space, &value, base + 4096, 1) &&
                   copy_from(*space, &value, base + 8192, 1) && value == 0x45 &&
                   copy_from(*space, &value, base + 8202, 1) && !value &&
                   copy_from(*space, &value, base + 16383, 1) && !value &&
                   executable(*space, base) && !executable(*space, base + 8192);
            completed = true;
        }
        release_space(*space);
    }
    memory::deallocate(bytes);
    return okay && completed;
}
#endif

#if TUNIX_SELF_TESTS
#include "compressed_pager_tests.hpp"

namespace {
bool jit_memory_self_test() {
    auto* space = create_space();
    auto* scratch = static_cast<vm::compressed::Scratch*>(
        memory::allocate(sizeof(vm::compressed::Scratch), alignof(vm::compressed::Scratch)));
    const auto cap = vm::compressed::limit();
    vm::compressed::configure(16u << 20);
    auto run = [&] {
        if (!space || !scratch)
            return false;
        // Prime the page tables, then fail after the first page of a batch.
        const auto warm = jit_control(*space, TU_JIT_ALLOCATE, 0, 4096, 0);
        if (warm < 0 || !unmap(*space, warm, 4096))
            return false;
        frame_budget = 1;
        const auto failed = jit_control(*space, TU_JIT_ALLOCATE, 0, 8192, 0);
        frame_budget = SIZE_MAX;
        if (failed != -TU_ENOMEM || space->regions.count() || space->page_count ||
            space->draft_bytes || !share_process_space(*space))
            return false;
        const auto shared = jit_control(*space, TU_JIT_ALLOCATE, 0, 4096, 0);
        __atomic_sub_fetch(&space->process_owners, 1u, __ATOMIC_ACQ_REL);
        release_space(*space);
        if (shared != -TU_EACCES)
            return false;

        // A failed partial commitment must leave both boundaries usable.
        // Recycle adjacent batches together, checking fresh zero-fill and
        // that no live sealed batch can be overwritten by the compiler.
        const auto range = jit_control(*space, TU_JIT_RESERVE, 0, 16384, 0);
        if (range < 0 || space->page_count || space->draft_bytes)
            return false;
        const auto batch = uintptr_t(range) + 4096;
        frame_budget = 1;
        const auto unfunded = jit_control(*space, TU_JIT_COMMIT, batch, 8192, 0);
        frame_budget = SIZE_MAX;
        uint64_t stamp = 1;
        if (unfunded != -TU_ENOMEM || space->regions.count() != 1 || space->page_count ||
            jit_control(*space, TU_JIT_COMMIT, batch, 8192, 0) ||
            !copy_to(*space, batch, &stamp, sizeof(stamp)) ||
            jit_control(*space, TU_JIT_PUBLISH, batch, 8192, 0) ||
            jit_control(*space, TU_JIT_COMMIT, batch, 4096, 0) != -TU_EINVAL ||
            jit_control(*space, TU_JIT_DISCARD, batch, 4096, 0) != -TU_EINVAL ||
            jit_control(*space, TU_JIT_DISCARD, batch, 8192, 0) ||
            copy_from(*space, &stamp, batch, sizeof(stamp)) ||
            jit_control(*space, TU_JIT_COMMIT, range, 16384, 0) ||
            !copy_from(*space, &stamp, batch, sizeof(stamp)) || stamp ||
            jit_control(*space, TU_JIT_DISCARD, range, 16384, 0) ||
            !unmap(*space, range, 16384) || space->draft_bytes || space->page_count)
            return false;

        const auto start = jit_control(*space, TU_JIT_ALLOCATE, 0, 8192, 0);
        if (start < 0 || space->draft_bytes != 8192 || share_process_space(*space))
            return false;
        const auto at = uintptr_t(start);
        uint64_t pattern = 0xabcdef, value;
        if (!copy_to(*space, at, &pattern, sizeof(pattern)) ||
            (*leaf(*space, at) & (nx | writable)) != (nx | writable))
            return false;
        auto page = owned::reference(*leaf(*space, at) & address_mask);
        if (!page || compress_owned_page(*page, *scratch) || space->paged_count != 1 ||
            jit_control(*space, TU_JIT_PUBLISH, at, 8192, 0) || space->draft_bytes)
            return false;

        // Compressed drafts fault back with the new permissions. The adjacent
        // resident page must see the very same transition in its existing PTE.
        if (!copy_from(*space, &value, at, sizeof(value)) || value != pattern ||
            copy_to(*space, at, &pattern, sizeof(pattern)) ||
            protect(*space, at, 8192, read | write))
            return false;
        for (auto addr = at; addr < at + 8192; addr += 4096)
            if ((*leaf(*space, addr) & (present | nx | writable | cow | (1ull << 6))) != present)
                return false;
        auto* child = fork_space(*space);
        if (!child)
            return false;
        const bool inherited = !protect(*child, at, 4096, read | write) &&
                               !copy_to(*child, at, &pattern, sizeof(pattern)) &&
                               !compress_owned_page(*page, *scratch) &&
                               !copy_to(*child, at, &pattern, sizeof(pattern)) &&
                               copy_from(*child, &value, at, sizeof(value)) && value == pattern &&
                               (*leaf(*child, at) & (present | nx | writable | cow)) == present;
        release_space(*child);
        return inherited && unmap(*space, at, 8192) && !space->page_count && !space->paged_count &&
               !space->draft_bytes;
    };
    const bool result = run();
    if (space)
        release_space(*space);
    memory::deallocate(scratch);
    vm::compressed::configure(cap);
    return result;
}

bool owned_page_self_test() {
    static_assert(owned::Entry::locator(owned::Entry::encode(1)) == 1);
    static_assert(owned::Entry::locator(owned::Entry::encode(
                      owned::Entry::maximum_locator, true)) == owned::Entry::maximum_locator);
    static_assert(!owned::Entry::locator(image_evicted));
    static_assert(!owned::Entry::locator(present | owned::Entry::encode(1)));
    static_assert(!owned::Entry::encode(0) && !owned::Entry::locator(owned::Entry::compressed));
    constexpr uintptr_t base = 0x1200000;
    auto* parent = create_space();
    if (!parent)
        return false;
    Space* child = nullptr;
    FutexKey key;
    auto run = [&] {
        uint32_t value = 123, observed = 0;
        if (map_anonymous(*parent, base, 8192, read | write) != base ||
            !copy_to(*parent, base, &value, sizeof(value)))
            return false;
        const auto original = *leaf(*parent, base) & address_mask;
        owned::Info info;
        uint64_t word;
        if (!owned::inspect(original, info) || !info.identity || info.mappings != 1 ||
            info.references != 1 || info.pins || info.kind != owned::Kind::anonymous ||
            !owned::mapped(original, *parent, base) ||
            !acquire_futex_key(*parent, base, true, key, word) || word != value ||
            !owned::inspect(original, info) || info.pins != 1 || info.references != 2)
            return false;
        const auto identity = info.identity;
        owned::test_alias_budget(0);
        auto* refused = fork_space(*parent);
        owned::test_alias_budget(SIZE_MAX);
        if (refused) {
            release_space(*refused);
            return false;
        }
        if (!owned::inspect(original, info) || info.mappings != 1 || info.references != 2)
            return false;
        child = fork_space(*parent);
        if (!child || !owned::inspect(original, info) || info.identity != identity ||
            info.mappings != 2 || info.references != 3 || !owned::mapped(original, *child, base))
            return false;
        value = 456;
        if (!copy_to(*child, base, &value, sizeof(value)) ||
            !copy_from(*parent, &observed, base, sizeof(observed)) || observed != 123 ||
            !owned::inspect(original, info) || info.mappings != 1 || info.references != 2)
            return false;
        const auto changed = *leaf(*child, base) & address_mask;
        // The parent's wait reservation belongs to its VA, not to the child's alias.
        if (!resident_pinned(*parent, base) || resident_pinned(*child, base))
            return false;
        if (!owned::inspect(changed, info) || info.identity == identity || info.mappings != 1 ||
            info.kind != owned::Kind::anonymous || !copy_to(*parent, base, &value, sizeof(value)) ||
            !resident_pinned(*parent, base) || !protect(*parent, base, 4096, 0) ||
            !protect(*parent, base, 8192, read | write) || !unmap(*parent, base, 4096) ||
            !owned::inspect(original, info) || info.mappings || info.pins != 1 ||
            info.identity != identity || info.references != 1)
            return false;
        release_futex_key(key);
        if (owned::inspect(original, info) || resident_pinned(*parent, base))
            return false;
        if (map_anonymous(*parent, base, 4096, read | write) != base ||
            !copy_from(*parent, &observed, base, sizeof(observed)) || observed ||
            !owned::inspect(*leaf(*parent, base) & address_mask, info) || info.identity == identity)
            return false;
        return true;
    };
    const bool okay = run();
    owned::test_alias_budget(SIZE_MAX);
    release_futex_key(key);
    if (child)
        release_space(*child);
    release_space(*parent);
    if (okay)
        console::printf("vm-owned: identities, aliases, COW, pins and rollback passed\n");
    return okay;
}
}
#endif

bool memory_self_test() {
#if TUNIX_SELF_TESTS
    // Warm shadow failure paths first. Later test workers can protect a frame
    // in another huge direct-map region, publishing a permanent CET split table;
    // account those exact architectural allocations independently of VM leaks.
    if (!shadow_memory_self_test() || !vm::compressed::self_test() || !vm::pager::initialize())
        return false;
    memory::trim_heap();
    memory::drain_frame_caches();
    const auto before = memory::pages.free_pages();
    const auto shadow_before = memory::shadow_backing_table_pages();

    // Name the failing contract; a single aggregate panic hides race/rollback
    // failures when qualification changes CPU count or placement.
    const struct {
        const char* name;
        bool (*run)();
    } checks[] = {
        {"jit_memory_self_test", jit_memory_self_test},
        {"compressed_page_self_test", compressed_page_self_test},
        {"compressed_page_race_self_test", compressed_page_race_self_test},
        {"compressed_alias_self_test", compressed_alias_self_test},
        {"compressed_shared_self_test", compressed_shared_self_test},
        {"compressed_shared_aba_self_test", compressed_shared_aba_self_test},
        {"compressed_rollback_self_test", compressed_rollback_self_test},
        {"owned_page_self_test", owned_page_self_test},
        {"library_mapping_self_test", library_mapping_self_test},
        {"main_stack_self_test", main_stack_self_test},
        {"region_self_test", region_self_test},
        {"demand_self_test", demand_self_test},
        {"source_fault_revalidation_self_test", source_fault_revalidation_self_test},
        {"folio_batch", owned::test_folio_batch},
        {"pmd_self_test", pmd_self_test},
        {"bss_folio_self_test", bss_folio_self_test},
        {"transparent_folio_self_test", transparent_folio_self_test},
        {"isolation_self_test", isolation_self_test},
        {"service_mapping_self_test", service_mapping_self_test},
        {"service_mapping_capacity_self_test", service_mapping_capacity_self_test},
        {"resident_mapping_self_test", resident_mapping_self_test},
        {"shared_alias_pin_self_test", shared_alias_pin_self_test},
        {"shared_mapping_index_self_test", shared_mapping_index_self_test},
        {"shared_fault_result_self_test", shared_fault_result_self_test},
        {"shared_uid_accounting_self_test", shared_uid_accounting_self_test},
        {"shared_resize_transaction_self_test", shared_resize_transaction_self_test},
    };

    for (const auto& check : checks) {
        if (!check.run()) {
            console::printf("user-vm: self-test %s failed\n", check.name);
            return false;
        }
    }
    auto* parent = create_space();
    if (!parent || !map(*parent, 0x200000, 8192, read | write) || !map(*parent, 0x800000, 4096, 0))
        return false;
    uint32_t value = 123;
    if (!copy_to(*parent, 0x200000, &value, 4))
        return false;
    // Include the restricted-root preparation cost, then walk failures through
    // partial resident-table cloning instead of stopping at a fixed early budget.
    bool completed = false;
    for (size_t budget = 0; budget < 128; ++budget) {
        frame_budget = budget;
        auto* attempt = fork_space(*parent);
        frame_budget = SIZE_MAX;
        if (attempt) {
            release_space(*attempt);
            completed = true;
        }
        uint32_t observed;
        if (!copy_from(*parent, &observed, 0x200000, 4) || observed != value)
            return false;
        if (completed)
            break;
    }
    if (!completed)
        return false;
    auto* child = fork_space(*parent);
    if (!child)
        return false;
    uint32_t changed = 456;
    frame_budget = 0;
    const auto failed_copy = copy_to(*child, 0x200000, &changed, 4);
    frame_budget = SIZE_MAX;
    if (failed_copy)
        return false;
    // Atomic TID publication shares the checked-copy COW/permission contract.
    // The second page starts absent in both roots, then becomes shared by fork.
    if (!store_word(*parent, 0x201000, 0x12345678) || store_word(*parent, 0x201001, 0) ||
        store_word(*parent, 0x800000, 0))
        return false;
    auto* atomic_child = fork_space(*parent);
    if (!atomic_child)
        return false;
    frame_budget = 0;
    const auto failed_store = store_word(*atomic_child, 0x201000, 0);
    frame_budget = SIZE_MAX;
    uint32_t atomic_observed;
    if (failed_store || !store_word(*atomic_child, 0x201000, 0) ||
        !copy_from(*parent, &atomic_observed, 0x201000, 4) || atomic_observed != 0x12345678 ||
        !copy_from(*atomic_child, &atomic_observed, 0x201000, 4) || atomic_observed != 0 ||
        !protect(*atomic_child, 0x201000, 4096, read) || store_word(*atomic_child, 0x201000, 1))
        return false;
    release_space(*atomic_child);
    uint32_t observed;
    if (!copy_from(*child, &observed, 0x200000, 4) || observed != value ||
        !copy_to(*child, 0x200000, &changed, 4) || !copy_from(*parent, &observed, 0x200000, 4) ||
        observed != value || !protect(*child, 0x800000, 4096, read | write) ||
        !copy_to(*child, 0x800000, &changed, 4))
        return false;
    release_space(*child);
    release_space(*parent);
    memory::trim_heap();
    memory::drain_frame_caches();
    const auto after = memory::pages.free_pages();
    const auto permanent = memory::shadow_backing_table_pages() - shadow_before;
    if (after + permanent != before)
        console::printf("user-vm: allocator balance before=%u after=%u CET-split=%u\n", before,
                        after, permanent);
    else if (permanent)
        console::printf("user-vm: allocator balance includes %u permanent CET split tables\n",
                        permanent);
    return after + permanent == before;
#else
    return true;
#endif
}
}

#if TUNIX_SELF_TESTS
namespace kernel::user {
void test_vm_allocations(size_t frames, size_t metadata) {
    frame_budget = frames;
    metadata_budget = metadata;
}
}
#endif
