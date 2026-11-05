#include <kernel/file_cache.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/wait.hpp>
#include <kernel/debug.hpp>
#include <kernel/virtual_memory.hpp>
#include <tunix/abi.h>

namespace kernel::cache {
namespace {
struct Entry {
    Entry* next = nullptr;
    Object* object = nullptr;
    uint64_t page = 0;
    unsigned pins = 0;
    uint64_t version = 0;
    bool initialized = false, dirty = false;
    thread::Mutex contents;
    bool referenced = false;
    uint64_t frame = 0;
    uint8_t* bytes = nullptr;
};

// Bounded initial pool. Clean unpinned entries are reusable; eight slots are
// withheld from file data so a full dirty data set cannot starve metadata.
constinit Entry entries[maximum_capacity]{};
// Prepaid physical storage for the metadata progress reserve. Ordinary data
// cannot use these descriptors, even before the dynamic pool has grown.
alignas(4096) uint8_t emergency[metadata_reserve][page_size]{};
unsigned page_budget = capacity;
unsigned data_resident;
SpinLock index_lock;
unsigned hand;
Counters activity{};
#if TUNIX_SELF_TESTS
bool fail_frame_allocation;
#endif

void bump(uint64_t& value) {
    __atomic_add_fetch(&value, uint64_t(1), __ATOMIC_RELAXED);
}

Entry* buckets[64]{};

unsigned bucket(const Object* object, uint64_t page) {
    auto value = (uintptr_t(object) >> 4) ^ page;
    value ^= value >> 33;
    value *= 0xff51afd7ed558ccdull;
    return unsigned(value ^ (value >> 33)) & 63;
}

void remove(Entry& entry) { // index_lock held
    if (!entry.object)
        return;
    auto** link = &buckets[bucket(entry.object, entry.page)];
    while (*link != &entry) {
        if (!*link)
            debug::panic("cache", "missing indexed page");
        link = &(*link)->next;
    }
    *link = entry.next;
    entry.next = nullptr;
    if (entry.object->kind == Kind::data)
        --data_resident;
}

bool dirty(const Entry& entry) {
    return __atomic_load_n(&entry.dirty, __ATOMIC_ACQUIRE);
}

long failure(const Object& object) {
    return __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE);
}

void unpin(Entry& entry) {
    LockedIrq guard(index_lock);
    if (!entry.pins)
        debug::panic("cache", "page pin underflow");
    --entry.pins;
}

void fail(Object& object, long error) {
    long expected = 0;
    __atomic_compare_exchange_n(&object.failure, &expected, error < 0 ? error : -TU_EIO, false,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
}

void retain(Object& object) {
    auto old = __atomic_load_n(&object.references, __ATOMIC_RELAXED);
    do {
        if (!old || old == UINT32_MAX)
            debug::panic("cache", "invalid backing pin");
    } while (!__atomic_compare_exchange_n(&object.references, &old, old + 1, false,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

void release(Object* object) {
    if (!object)
        return;
    const auto old = __atomic_fetch_sub(&object->references, 1u, __ATOMIC_ACQ_REL);
    if (!old)
        debug::panic("cache", "backing reference underflow");
    if (old == 1) {
        if (!object->destroy)
            debug::panic("cache", "backing lost initial owner");
        object->destroy(object);
    }
}

long acquire(Object& object, uint64_t page, Lease& output, uint64_t owner) {
    if (output || !object.read || page > UINT64_MAX / page_size)
        return -TU_EINVAL;
    if (const auto error = failure(object))
        return error;
    Entry* selected = nullptr;
    Object* retired = nullptr;
    {
        LockedIrq guard(index_lock);
        if (object.exclusive != owner)
            return -TU_EBUSY;
        for (auto* entry = buckets[bucket(&object, page)]; entry; entry = entry->next) {
            if (entry->object == &object && entry->page == page) {
                if (entry->pins == UINT32_MAX)
                    return -TU_EAGAIN;
                entry->referenced = true;
                bump(activity.hits);
                selected = entry;
                ++entry->pins;
                break;
            }
        }
        if (!selected) {
            bump(activity.misses);
            for (unsigned i = 0; i < page_budget * 2; ++i) {
                const auto slot = (hand + i) % page_budget;
                auto& entry = entries[slot];
                if (object.kind == Kind::data && slot < metadata_reserve)
                    continue;
                if (entry.pins || dirty(entry) || (entry.object && failure(*entry.object)))
                    continue;
                // At the data ceiling, replace another data page only. Neither
                // free nor metadata slots can consume the progress reserve.
                if (object.kind == Kind::data && data_resident >= page_budget - metadata_reserve &&
                    (!entry.object || entry.object->kind != Kind::data))
                    continue;
                if (entry.object && entry.referenced) {
                    entry.referenced = false;
                    continue; // Second chance; a sequential scan cannot instantly evict a hit.
                }
                selected = &entry;
                hand = (slot + 1) % page_budget;
                entry.referenced = true;
                retired = entry.object;
                remove(entry);
                retain(object); // Atomic only; no backend callback under index lock.
                entry.object = &object;
                if (object.kind == Kind::data)
                    ++data_resident;
                entry.page = page;
                entry.pins = 1;
                entry.initialized = false;
                entry.version = 0;
                const auto key = bucket(&object, page);
                entry.next = buckets[key];
                buckets[key] = &entry;
                break;
            }
        }
    }
    release(retired); // May reclaim a filesystem context; always outside index lock.
    if (!selected) {
        bump(activity.pressure);
        return -TU_EAGAIN;
    }
    if (!selected->contents.lock()) {
        unpin(*selected);
        return -TU_EINTR;
    }
    long error = failure(object);
    if (!error && !selected->bytes) {
        const auto slot = unsigned(selected - entries);
        uint64_t frame = 0;
        if (slot >= metadata_reserve) {
#if TUNIX_SELF_TESTS
            if (!__atomic_exchange_n(&fail_frame_allocation, false, __ATOMIC_RELAXED))
#endif
                frame = memory::pages.allocate();
        }
        auto* bytes = slot < metadata_reserve
                          ? emergency[slot]
                          : static_cast<uint8_t*>(memory::physical_pointer({frame}));
        if (slot >= metadata_reserve && (!frame || !bytes)) {
            if (frame && !memory::pages.release(frame))
                debug::panic("cache", "allocation rollback lost frame");
            bump(activity.pressure);
            error = -TU_ENOMEM;
        } else {
            LockedIrq guard(index_lock);
            selected->frame = frame;
            selected->bytes = bytes;
        }
    }
    if (!error && !selected->initialized) {
        bump(activity.fills);
        error = object.read(object.context, page, selected->bytes);
        if (error)
            bump(activity.fill_errors);
        selected->initialized = !error;
    }
    if (!error)
        error = failure(object);
    if (error) {
        selected->contents.unlock();
        unpin(*selected);
        return error < 0 ? error : -TU_EIO;
    }
    output.entry_ = selected;
    return 0;
}

Lease::Lease(Lease&& other) : entry_(other.entry_) {
    other.entry_ = nullptr;
}

Lease& Lease::operator=(Lease&& other) {
    if (this != &other) {
        reset();
        entry_ = other.entry_;
        other.entry_ = nullptr;
    }
    return *this;
}

Lease::~Lease() {
    reset();
}

const uint8_t* Lease::data() const {
    return entry_ ? static_cast<Entry*>(entry_)->bytes : nullptr;
}

uint8_t* Lease::writable() {
    if (!entry_)
        return nullptr;
    auto& entry = *static_cast<Entry*>(entry_);
    if (!entry.object->writable || !entry.object->write || failure(*entry.object) ||
        __atomic_load_n(&entry.object->frozen, __ATOMIC_ACQUIRE))
        return nullptr;
    if (entry.version == UINT64_MAX) {
        fail(*entry.object, -TU_EOVERFLOW);
        return nullptr;
    }
    ++entry.version;
    __atomic_store_n(&entry.dirty, true, __ATOMIC_RELEASE);
    return entry.bytes;
}

void Lease::reset() {
    if (!entry_)
        return;
    auto& entry = *static_cast<Entry*>(entry_);
    entry_ = nullptr;
    entry.contents.unlock();
    unpin(entry);
}

long flush(Object& object, uint64_t owner) {
    if (!object.writeback.lock())
        return -TU_EINTR;

    struct Unlock {
        thread::Mutex& mutex;

        ~Unlock() {
            mutex.unlock();
        }
    } unlock{object.writeback};

    if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE) != owner)
        return -TU_EBUSY;
    if (const auto error = failure(object))
        return error;
    if (__atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE))
        return -TU_EROFS;
    Entry* written[capacity]{};
    uint64_t versions[capacity]{};
    long error = 0;
    bool fenced = false;
    unsigned cursor = 0;
    while (cursor < maximum_capacity) {
        unsigned count = 0;
        {
            // Snapshot/pin a bounded batch under one index acquisition. Do not
            // acquire this lock once per clean descriptor on every 4-KiB edit.
            LockedIrq guard(index_lock);
            while (cursor < maximum_capacity && count < capacity) {
                auto& entry = entries[cursor++];
                if (entry.object != &object || !dirty(entry))
                    continue;
                if (entry.pins == UINT32_MAX) {
                    error = -TU_EAGAIN;
                    break;
                }
                ++entry.pins;
                written[count++] = &entry;
            }
        }
        for (unsigned i = 0; i < count && !error; ++i) {
            auto& entry = *written[i];
            if (!entry.contents.lock()) {
                error = -TU_EINTR;
                break;
            }
            versions[i] = entry.version;
            error = failure(object);
            if (!error) {
                bump(activity.writes);
                error = object.write ? object.write(object.context, entry.page, entry.bytes)
                                     : -TU_EROFS;
            }
            entry.contents.unlock();
            if (error) {
                if (error != -TU_EAGAIN)
                    fail(object, error);
                break;
            }
        }
        // Keep pages pinned AND dirty until the durability fence acknowledges the
        // batch. Concurrent modifications advance version and survive this flush.
        if (!error && count) {
            fenced = true;
            bump(activity.fences);
            error = object.flush ? object.flush(object.context) : object.writable ? -TU_ENOTSUP : 0;
            if (error && error != -TU_EAGAIN)
                fail(object, error);
        }
        for (unsigned i = 0; i < count; ++i) {
            auto& entry = *written[i];
            if (!error) {
                if (!entry.contents.lock()) {
                    error = -TU_EINTR;
                } else {
                    if (entry.version == versions[i])
                        __atomic_store_n(&entry.dirty, false, __ATOMIC_RELEASE);
                    entry.contents.unlock();
                }
            }
            unpin(entry);
        }
        if (error)
            break;
    }
    if (!error && !fenced) {
        bump(activity.fences);
        error = object.flush ? object.flush(object.context) : object.writable ? -TU_ENOTSUP : 0;
        if (error && error != -TU_EAGAIN)
            fail(object, error);
    }
    return error < 0 ? error : error ? -TU_EIO : 0;
}

long freeze(Object& object) {
    // Admission never waits behind writeback, which may itself need a page held
    // by the caller or another filesystem preparation. Retry from thread context.
    if (!object.writeback.try_lock())
        return -TU_EBUSY;

    struct Unlock {
        thread::Mutex& mutex;

        ~Unlock() {
            mutex.unlock();
        }
    } unlock{object.writeback};

    if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE))
        return -TU_EBUSY;
    if (const auto error = failure(object))
        return error;
    const auto owners = __atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE);
    if (owners == UINT32_MAX)
        return -TU_EAGAIN;
    if (owners) {
        LockedIrq guard(index_lock);
        __atomic_store_n(&object.frozen, owners + 1, __ATOMIC_RELEASE);
        return 0;
    }
    if (!!object.begin_read != !!object.end_read)
        return -TU_ENOTSUP;
    if (object.begin_read) {
        const auto error = object.begin_read(object.context);
        if (error)
            return error;
    }

    unsigned retired = 0;
    long error = 0;
    {
        LockedIrq guard(index_lock);
        // First check the entire identity; never partially invalidate on failure.
        for (const auto& entry : entries)
            if (entry.object == &object && (entry.pins || dirty(entry))) {
                error = -TU_EBUSY;
                break;
            }
        if (const auto failed = failure(object))
            error = failed; // A retiring page owner may have failed since admission began.
        if (!error) {
            __atomic_store_n(&object.frozen, 1u, __ATOMIC_RELEASE);
            for (auto& entry : entries) {
                if (entry.object != &object)
                    continue;
                remove(entry);
                entry.object = nullptr;
                entry.initialized = false;
                ++retired;
            }
        }
    }
    // Drop cached references and roll back admission outside the index lock.
    for (unsigned i = 0; i < retired; ++i)
        release(&object);
    if (error && object.end_read)
        object.end_read(object.context);
    return error;
}

void thaw(Object& object) {
    if (!object.writeback.lock())
        debug::panic("cache", "invalid read lease release context");
    const auto owners = __atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE);
    if (!owners)
        debug::panic("cache", "read lease underflow");
    {
        LockedIrq guard(index_lock);
        __atomic_store_n(&object.frozen, owners - 1, __ATOMIC_RELEASE);
    }
    if (owners == 1 && object.end_read)
        object.end_read(object.context);
    object.writeback.unlock();
}

// The caller holds writeback. Cache pins make admission transactional: no page
// content owner can survive a successful epoch transition.
namespace {
long retire_clean(Object& object, uint64_t publish, bool releasing) {
    unsigned retired = 0;
    {
        LockedIrq guard(index_lock);
        if (const auto error = failure(object))
            return error;
        for (const auto& entry : entries)
            if (entry.object == &object && (entry.pins || dirty(entry)))
                return -TU_EBUSY;
        if (!releasing)
            __atomic_store_n(&object.exclusive, publish, __ATOMIC_RELEASE);
        for (auto& entry : entries) {
            if (entry.object != &object)
                continue;
            remove(entry);
            entry.object = nullptr;
            entry.initialized = false;
            ++retired;
        }
    }
    while (retired--)
        release(&object);
    return 0;
}
}

long claim(Object& object, uint64_t& owner) {
    if (!object.writeback.try_lock())
        return -TU_EBUSY;

    struct Unlock {
        thread::Mutex& m;

        ~Unlock() {
            m.unlock();
        }
    } unlock{object.writeback};

    if (object.exclusive || object.frozen)
        return -TU_EBUSY;
    if (!object.writable || !object.begin_write || !object.end_write)
        return -TU_ENOTSUP;
    {
        LockedIrq guard(index_lock);
        if (const auto error = failure(object))
            return error;
        for (const auto& entry : entries)
            if (entry.object == &object && (entry.pins || dirty(entry)))
                return -TU_EBUSY;
        // Close cache admission BEFORE changing the backend owner. No callback
        // can race rollback or accidentally submit through a provisional owner.
        __atomic_store_n(&object.exclusive, UINT64_MAX, __ATOMIC_RELEASE);
    }
    uint64_t epoch = 0;
    auto error = object.begin_write(object.context, epoch);
    if (!error) {
        if (!epoch || epoch == UINT64_MAX)
            debug::panic("cache", "invalid write owner epoch");
        error = retire_clean(object, epoch, false);
        if (error && !object.end_write(object.context))
            debug::panic("cache", "write admission rollback");
    }
    if (error) {
        LockedIrq guard(index_lock);
        __atomic_store_n(&object.exclusive, uint64_t(0), __ATOMIC_RELEASE);
        return error;
    }
    owner = epoch;
    return 0;
}

long unclaim(Object& object, uint64_t owner) {
    if (!object.writeback.try_lock())
        return -TU_EBUSY;

    struct Unlock {
        thread::Mutex& m;

        ~Unlock() {
            m.unlock();
        }
    } unlock{object.writeback};

    if (!owner || owner != object.exclusive)
        return -TU_EINVAL;
    if (auto error = retire_clean(object, owner, true))
        return error;
    if (!object.end_write(object.context))
        return -TU_EBUSY;
    {
        LockedIrq guard(index_lock);
        __atomic_store_n(&object.exclusive, uint64_t(0), __ATOMIC_RELEASE);
    }
    return 0;
}

void poison(Object& object, long error) {
    fail(object, error);
}

#if TUNIX_SELF_TESTS
void fail_next_frame_allocation() {
    __atomic_store_n(&fail_frame_allocation, true, __ATOMIC_RELAXED);
}
#endif

long configure(unsigned pages) {
    if (pages < capacity || pages > maximum_capacity)
        return -TU_EINVAL;
    LockedIrq guard(index_lock);
    for (unsigned i = pages; i < maximum_capacity; ++i)
        if (entries[i].object || entries[i].pins || entries[i].frame)
            return -TU_EBUSY;
    page_budget = pages;
    hand %= pages;
    return 0;
}

long read(Object& object, uint64_t offset, void* output, size_t bytes, uint64_t owner) {
    if ((!output && bytes) || bytes > UINT64_MAX - offset)
        return -TU_EINVAL;
    auto* target = static_cast<uint8_t*>(output);
    while (bytes) {
        Lease page;
        if (auto error = acquire(object, offset / page_size, page, owner))
            return error;
        const auto within = size_t(offset % page_size);
        const auto amount = bytes < page_size - within ? bytes : page_size - within;
        for (size_t i = 0; i < amount; ++i)
            target[i] = page.data()[within + i];
        target += amount;
        offset += amount;
        bytes -= amount;
    }
    return 0;
}

size_t reclaim(size_t maximum) {
    size_t count = 0, work = 0;
    for (auto& entry : entries) {
        if (work == maximum)
            break;
        Object* retired;
        uint64_t frame;
        {
            LockedIrq guard(index_lock);
            if ((!entry.object && !entry.frame) || entry.pins || dirty(entry) ||
                (entry.object && failure(*entry.object)))
                continue;
            retired = entry.object;
            frame = entry.frame;
            remove(entry);
            entry.object = nullptr;
            entry.initialized = false;
            entry.frame = 0;
            entry.bytes = nullptr;
        }
        ++work; // Orphan frames from epoch invalidation consume the same work budget.
        // A new admission may reuse the descriptor, but never this detached frame.
        if (frame && !memory::pages.release(frame))
            debug::panic("cache", "reclaim lost physical frame");
        release(retired);
        if (retired) {
            bump(activity.reclaimed);
            ++count;
        }
    }
    return count;
}

Counters counters() {
    return {__atomic_load_n(&activity.hits, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.misses, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.fills, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.fill_errors, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.writes, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.fences, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.reclaimed, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.pressure, __ATOMIC_RELAXED)};
}

Statistics statistics() {
    Statistics result{};
    LockedIrq guard(index_lock);
    result.budget = page_budget;
    for (const auto& entry : entries) {
        result.frames += !!entry.frame;
        if (!entry.object)
            continue;
        ++result.resident;
        result.pinned += !!entry.pins;
        result.dirty += dirty(entry);
        result.failed += !!failure(*entry.object);
    }
    return result;
}

bool writeback_step() {
    static unsigned cursor;
    Object* selected = nullptr;
    uint64_t owner = 0;
    {
        LockedIrq guard(index_lock);
        for (unsigned i = 0; i < page_budget; ++i) {
            auto& entry = entries[cursor++ % page_budget];
            if (!entry.object || !dirty(entry) || failure(*entry.object))
                continue;
            owner = __atomic_load_n(&entry.object->exclusive, __ATOMIC_ACQUIRE);
            if (owner == UINT64_MAX || __atomic_load_n(&entry.object->frozen, __ATOMIC_ACQUIRE))
                continue;
            selected = entry.object;
            retain(*selected);
            break;
        }
    }
    if (!selected)
        return false;
    // Epoch revalidation and backend serialization occur inside flush. A stale
    // selection cannot cross a freeze/claim transition or authorize raw access.
    (void)flush(*selected, owner);
    release(selected);
    return true;
}

bool start_writeback() {
    static bool started;
    if (started)
        return false;
    // Keep the initial budget on small guests; cap growth at 8 MiB. This is a
    // ceiling, not preallocation, and never consumes anonymous/service backing.
    const auto free = memory::pages.free_pages();
    const auto target = free / 16 < maximum_capacity ? free / 16 : maximum_capacity;
    if (target > capacity && configure(unsigned(target)))
        return false;
    auto* worker = thread::create(
        [](void*) {
            for (;;) {
                (void)writeback_step();
                if (memory::pages.free_pages() < 1024)
                    (void)reclaim(64);
                thread::sleep_until(clock::now() + 10000000);
            }
        },
        nullptr);
    if (!worker)
        return false;
    thread::release(*worker);
    started = true;
    return true;
}

}
