#include <kernel/storage_profile.hpp>
#include <kernel/tuning.hpp>
#include <kernel/clock.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/partition_media.hpp>
#include <kernel/block_cache.hpp>
#include <kernel/partition_view.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/heap.hpp>
#include <kernel/scratch.hpp>
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>
#include <new>
#include <tunix/abi.h>

namespace kernel::file_pages {
struct Domain::Alias {
    Alias* next = nullptr;
    Resident* resident = nullptr;
    Ownership ownership;
    ObjectNode key{};
};

struct Resident {
    Source* source;
    uint64_t page;
    Layout layout;
    Resident* next = nullptr;
    Resident* previous = nullptr;
    ObjectNode page_node{};
    Resident* domain_next = nullptr;
    Resident* domain_previous = nullptr;
    // The common contiguous page needs just one physical ownership record.
    Domain::Alias first_alias{};
    Domain::Alias* extra_aliases = nullptr;

    Domain::Alias& alias_at(unsigned index) {
        return index ? extra_aliases[index - 1] : first_alias;
    }
    unsigned aliases_used = 0;
    unsigned valid = 4096; ///< Published EOF prefix, independent of delayed inode metadata copy.
    bool active = true;    ///< Release-published only after canonical replacement is dirty.
    unsigned preparations = 0; ///< Domain-exclusive reservations prevent eviction/revocation.
};

/** Driver tickets retain DMA staging, not pointers into these cache frames.
 * Only collection under Domain + ordered contents locks copies completed bytes.
 * Pending residents reserve capacity but publish no physical alias ownership. */
struct ReadAhead {
    // count is the reservation lifetime, independent of whether device admission
    // succeeded. Even a refused request must release these private destinations.
    struct Window {
        cache::ReadBatch pages;
        cache::DeviceRead device;
        block::ReadSpan spans[cache::io_pages * 8];
        Resident* residents[cache::io_pages]{};
        uint64_t first = 0; ///< First logical page; collection can select an intersecting window.
        uint64_t generation = 0; ///< Layout proof captured before dropping Domain admission.
        unsigned count = 0;
        bool cancelled = false; ///< Sticky: later progress can drain but never publish bytes.
    } windows[4];

    uint64_t horizon = 0; ///< First not-yet-predicted logical page, independent of completed slots.
    unsigned active = 0;
};

/** Layout-pinned write snapshots outlive the preparing syscall. Data remains
 * dirty until completion validates its version; no second flight may snapshot
 * the same entry meanwhile. Retirement drains before releasing physical blocks. */
struct WriteBehind {
    struct Window {
        cache::WritebackBatch pages;
        cache::DeviceWrite device;
        memory::ScratchAllocation snapshot;
        block::WriteSpan spans[block::read_span_limit];
        Resident* residents[cache::write_io_pages]{};
        /// Snapshot owned even if start failed before a device ticket existed.
        bool active = false;
        long error = 0; ///< Admission failure before a device ticket exists.
    } windows[2];

    unsigned active = 0;
};

namespace {
void warm_run(Source&, uint64_t first, unsigned maximum);

// Range turnover reuses descriptor storage as well as page frames. No backing,
// alias, inode or mapping reference survives in the bounded idle list.
void* resident_storage(Domain& d) {
    if (!d.spare_residents)
        return memory::allocate(sizeof(Resident));
    auto* r = d.spare_residents;
    d.spare_residents = r->next;
    --d.spare_count;
    r->~Resident();
    return r;
}

void release_resident(Domain& d, Resident& r) {
    memory::deallocate(r.extra_aliases);
    r.extra_aliases = nullptr;
    if (d.spare_count == cache::io_pages) {
        r.~Resident();
        memory::deallocate(&r);
        return;
    }
    r = Resident{};
    r.next = d.spare_residents;
    d.spare_residents = &r;
    ++d.spare_count;
}

void trim_descriptors(Domain& d) {
    while (d.spare_residents) {
        auto* r = d.spare_residents;
        d.spare_residents = r->next;
        r->~Resident();
        memory::deallocate(r);
    }
    d.spare_count = 0;
}

unsigned residency_limit() {
    const auto requested = unsigned(tuning::get(tuning::file_pages));
    const auto available = cache::budget() - cache::metadata_reserve;
    return requested && requested < available ? requested : available;
}

Domain::Alias* first_alias(Domain& d, uint64_t page) {
    auto* key = d.alias_index.find(page);
    return key ? static_cast<Domain::Alias*>(key->object) : nullptr;
}

Domain::Alias* alias(Domain& domain, uint64_t sector) {
    for (auto* a = first_alias(domain, sector / 8); a; a = a->next)
        if ((a->ownership.mask & (1u << (sector % 8))) &&
            __atomic_load_n(&a->resident->active, __ATOMIC_ACQUIRE))
            return a;
    return nullptr;
}

Resident* find(Source& source, uint64_t page) {
    auto* node = source.page_index.find(page);
    return node ? static_cast<Resident*>(node->object) : nullptr;
}

void detach_locked(Resident&);

// New private residents only. Install all claims under one physical-writeback
// and alias admission; an overlap rolls back the installed prefix before return.
long attach_many(Resident* const* residents, unsigned count,
                 Resident* const* replacing = nullptr) {
    if (!count)
        return 0;
    auto& d = *residents[0]->source->domain;
    if (!d.writer)
        return 0;
    unsigned sizes[cache::io_pages];
    for (unsigned i = 0; i < count; ++i) {
        Ownership owners[8];
        if (!ownership(residents[i]->layout, d.base(), owners, sizes[i]))
            return -TU_EIO;
        if (sizes[i] > 1) {
            auto* extra = static_cast<Domain::Alias*>(
                memory::allocate(sizeof(Domain::Alias) * (sizes[i] - 1), alignof(Domain::Alias)));
            if (!extra)
                return -TU_ENOMEM;
            residents[i]->extra_aliases = extra;
            for (unsigned j = 1; j < sizes[i]; ++j)
                new (&extra[j - 1]) Domain::Alias{};
        }
        for (unsigned j = 0; j < sizes[i]; ++j) {
            auto& a = residents[i]->alias_at(j);
            a.resident = residents[i];
            a.ownership = owners[j];
        }
    }
    auto& physical = *d.backing();
    if (!physical.writeback.lock())
        return -TU_EINTR;

    struct Unlock {
        thread::Mutex& mutex;

        ~Unlock() {
            mutex.unlock();
        }
    } unlock{physical.writeback};

    LockedIrq lock(d.alias_lock);
    for (unsigned i = 0; i < count; ++i) {
        auto& resident = *residents[i];
        for (unsigned j = 0; j < sizes[i]; ++j) {
            auto& entry = resident.alias_at(j);
            auto* head = first_alias(d, entry.ownership.page);
            for (auto* a = head; a; a = a->next)
                if ((a->ownership.mask & entry.ownership.mask) &&
                    (!replacing || a->resident != replacing[i])) {
                    for (unsigned undo = 0; undo <= i; ++undo) {
                        detach_locked(*residents[undo]);
                        residents[undo]->aliases_used = 0;
                    }
                    return -TU_EIO;
                }
            if (head) {
                entry.next = head->next;
                head->next = &entry;
            } else if (!d.alias_index.insert(entry.key, entry.ownership.page, &entry)) {
                debug::panic("file-cache", "duplicate physical key");
            }
            ++resident.aliases_used;
        }
    }
    return 0;
}

// Physical writeback and alias_lock are held across the complete batch.
void detach_locked(Resident& resident) {
    auto& d = *resident.source->domain;
    for (unsigned i = 0; i < resident.aliases_used; ++i) {
        auto& a = resident.alias_at(i);
        auto* head = first_alias(d, a.ownership.page);
        if (!head)
            debug::panic("file-cache", "lost physical key");
        if (head == &a) {
            if (!d.alias_index.remove(a.key) ||
                (a.next && !d.alias_index.insert(a.next->key, a.ownership.page, a.next)))
                debug::panic("file-cache", "lost physical representative");
        } else {
            auto** link = &head->next;
            while (*link && *link != &a)
                link = &(*link)->next;
            if (!*link)
                debug::panic("file-cache", "lost sector owner");
            *link = a.next;
        }
        a.next = nullptr;
    }
}

void detach_many(Resident* const* residents, unsigned count) {
    auto& d = *residents[0]->source->domain;
    if (!d.writer)
        return;
    // A physical write cannot retain an ownership mask across retirement.
    if (!d.backing()->writeback.lock())
        debug::panic("file-cache", "alias retirement context");
    {
        LockedIrq lock(d.alias_lock);
        for (unsigned i = 0; i < count; ++i)
            detach_locked(*residents[i]);
    }
    d.backing()->writeback.unlock();
}

void detach(Resident& resident) {
    auto* pointer = &resident;
    detach_many(&pointer, 1);
}

void publish_resident(Resident& r) {
    auto& s = *r.source;
    auto& d = *s.domain;
    if (!s.page_index.insert(r.page_node, r.page, &r))
        debug::panic("file-cache", "duplicate canonical page");
    r.next = s.pages;
    if (s.pages)
        s.pages->previous = &r;
    s.pages = &r;
    r.domain_next = d.resident;
    if (d.resident)
        d.resident->domain_previous = &r;
    else
        d.oldest = &r;
    d.resident = &r;
    ++d.pages;
    // Fills retire only clean physical shadows. Prepared writes retire their
    // superseded dirty shadows in WriteBatch::finish, after canonical publication.
    // Partial-page metadata neighbors retain physical ownership and dirty state.
    if (d.writer && r.active)
        for (unsigned i = 0; i < r.layout.count; ++i) {
            const auto& extent = r.layout.extents[i];
            const auto begin = d.base() + extent.disk, end = begin + extent.bytes;
            for (auto page = begin / 4096; page <= (end - 1) / 4096; ++page)
                if (d.owned_mask(page) == 255)
                    (void)cache::invalidate(*d.backing(), page, 1, d.epoch(), false);
        }
}

// The caller holds lifecycle/layout and domain admission. All output frames are
// private uninitialized cache entries until the whole callback succeeds. No
// eviction occurs while the cache holds these ordered contents locks.
long fill_pages_impl(void* context, uint64_t first, void* const* output, unsigned count,
                     bool demand) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::file_fill, count * 4096);
    auto& s = *static_cast<Source*>(context);
    auto& d = *s.domain;
    if (!count || count > cache::io_pages || count > residency_limit() ||
        d.pages > residency_limit() - count)
        return -TU_EAGAIN;
    if (auto error = s.map_range(first, count, d.layouts))
        return error;
    Resident* residents[cache::io_pages]{};
    unsigned spans = 0, attached = 0;
    long error = 0;
    for (unsigned i = 0; i < count && !error; ++i) {
        if (find(s, first + i)) {
            error = -TU_EIO;
            break;
        }
        auto* storage = resident_storage(d);
        if (!storage) {
            error = -TU_ENOMEM;
            break;
        }
        residents[i] = new (storage) Resident{&s, first + i, d.layouts[i]};
        const auto remaining = s.size - (first + i) * 4096;
        residents[i]->valid = remaining < 4096 ? unsigned(remaining) : 4096;
        auto* out = static_cast<uint8_t*>(output[i]);
        if (tuning::get(tuning::read_zero_full)) {
            for (unsigned byte = 0; byte < 4096; ++byte)
                out[byte] = 0;
        } else {
            d.layouts[i].clear_holes(out);
        }
        for (unsigned j = 0; j < d.layouts[i].count; ++j) {
            const auto& e = d.layouts[i].extents[j];
            if (e.disk > d.length() || e.bytes > d.length() - e.disk) {
                error = -TU_EIO;
                break;
            }
            d.reads[spans++] = {d.base() + e.disk, out + e.offset, e.bytes};
        }
    }
    // A physical dirty version must reach media before direct reads bypass that
    // residency. Domain exclusion preserves layouts through all request retirements.
    if (!error && d.writer && __atomic_load_n(&d.backing()->dirty_pages, __ATOMIC_ACQUIRE))
        error = cache::writeback(*d.backing(), cache::maximum_capacity, d.epoch()).error;
    if (!error && spans)
        error = cache::device_read_ranges(*d.backing(), d.reads, spans,
                                          demand ? 1 : unsigned(tuning::get(tuning::read_inflight)),
                                          d.epoch(), demand ? cache::ReadAdmission::progress
                                                            : cache::ReadAdmission::bulk);
    if (!error) {
        for (unsigned i = 0; i < count; ++i) {
            const auto tail = s.size - (first + i) * 4096;
            if (tail < 4096)
                for (unsigned byte = unsigned(tail); byte < 4096; ++byte)
                    static_cast<uint8_t*>(output[i])[byte] = 0;
        }
        error = attach_many(residents, count);
        if (!error)
            attached = count;
    }
    if (error) {
        while (attached)
            detach(*residents[--attached]);
        for (auto* r : residents)
            if (r) {
                release_resident(d, *r);
            }
        return error;
    }
    for (unsigned i = 0; i < count; ++i)
        publish_resident(*residents[i]);
    return 0;
}

long fill_pages(void* context, uint64_t first, void* const* output, unsigned count) {
    return fill_pages_impl(context, first, output, count, false);
}

long fill(void* context, uint64_t page, void* output) {
    auto& source = *static_cast<Source*>(context);
    while (source.domain->pages >= residency_limit())
        if (auto error = source.domain->trim_one())
            return error;
    return fill_pages_impl(context, page, &output, 1, true);
}

long write_page(void* context, uint64_t page, const void* input) {
    auto& s = *static_cast<Source*>(context);
    auto& d = *s.domain;
    auto* r = find(s, page);
    if (!r || !r->active)
        return -TU_EIO;
    const auto* in = static_cast<const uint8_t*>(input);
    const auto valid = r->valid;
    for (unsigned i = 0; i < 4096; ++i)
        d.staging[i] = i < valid ? in[i] : 0;
    for (unsigned i = 0; i < r->layout.count; ++i) {
        const auto& e = r->layout.extents[i];
        if (auto error = d.raw_write(e.disk, d.staging + e.offset, e.bytes))
            return error;
    }
    return 0;
}

// Cache holds ordered contents leases and domain admission through completion.
// Merge adjacent disk slices, not merely adjacent logical pages: holes and
// fragmented files must never cause writes into another owner's sectors.
long write_pages(void* context, uint64_t first, const void* const* input, unsigned count) {
    auto& s = *static_cast<Source*>(context);
    auto& d = *s.domain;
    if (!count || count > cache::write_io_pages)
        return -TU_EINVAL;
    for (unsigned i = 0; i < count; ++i)
        if (!find(s, first + i) || !find(s, first + i)->active)
            return -TU_EIO;
    unsigned spans = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto& r = *find(s, first + i);
        const auto valid = r.valid;
        auto* snapshot = d.write_batch + i * 4096;
        const auto bytes = valid < 4096 ? size_t(valid) : 4096;
        x86::copy_ram(snapshot, input[i], bytes);
        for (size_t n = bytes; n < 4096; ++n)
            snapshot[n] = 0;
        for (unsigned j = 0; j < r.layout.count; ++j) {
            const auto& e = r.layout.extents[j];
            if (e.disk > d.length() || e.bytes > d.length() - e.disk)
                return -TU_EIO;
            d.writes[spans++] = {d.base() + e.disk, snapshot + e.offset, e.bytes};
        }
    }
    const auto error =
        spans ? cache::device_write_ranges(*d.backing(), d.writes, spans,
                                           unsigned(tuning::get(tuning::write_inflight)), d.epoch())
              : 0;
    if (error && error != -TU_EAGAIN)
        d.writer->poison(error);
    return error;
}

void unlink_resident(Resident& r, bool detached = false) {
    auto& s = *r.source;
    auto& d = *s.domain;
    if (!detached)
        detach(r);
    if (!s.page_index.remove(r.page_node))
        debug::panic("file-cache", "missing canonical page");
    if (r.previous)
        r.previous->next = r.next;
    else
        s.pages = r.next;
    if (r.next)
        r.next->previous = r.previous;
    if (r.domain_previous)
        r.domain_previous->domain_next = r.domain_next;
    else
        d.resident = r.domain_next;
    if (r.domain_next)
        r.domain_next->domain_previous = r.domain_previous;
    else
        d.oldest = r.domain_previous;
    --d.pages;
    release_resident(d, r);
}

// Both descriptors refer to the same canonical frame. The old owner remains
// discoverable until the prepared bytes have been published. Physical writeback
// is excluded by the backend publication lease while the masks are switched.
void replace_resident(Resident& old, Resident& replacement) {
    auto& s = *old.source;
    auto& d = *s.domain;
    {
        LockedIrq lock(d.alias_lock);
        detach_locked(old);
        __atomic_store_n(&replacement.active, true, __ATOMIC_RELEASE);
    }
    if (!s.page_index.remove(old.page_node) ||
        !s.page_index.insert(replacement.page_node, replacement.page, &replacement))
        debug::panic("file-cache", "lost relayout page index");
    replacement.previous = old.previous;
    replacement.next = old.next;
    if (old.previous)
        old.previous->next = &replacement;
    else
        s.pages = &replacement;
    if (old.next)
        old.next->previous = &replacement;
    replacement.domain_previous = old.domain_previous;
    replacement.domain_next = old.domain_next;
    if (old.domain_previous)
        old.domain_previous->domain_next = &replacement;
    else
        d.resident = &replacement;
    if (old.domain_next)
        old.domain_next->domain_previous = &replacement;
    else
        d.oldest = &replacement;
    release_resident(d, old);
}

long retire_physical_shadows(Domain& d, Resident* const* residents, unsigned count) {
    if (!d.writer)
        return 0;
    // Ownership may be physically fragmented or share metadata neighbors.
    // Merge only overlapping/adjacent physical pages, never gaps, and retain
    // masks until every physical and canonical invalidation has succeeded.
    using Range = Domain::RetirementRange;
    auto* ranges = d.retirement;

    unsigned used = 0;
    for (unsigned i = 0; i < count; ++i)
        for (unsigned j = 0; j < residents[i]->layout.count; ++j) {
            const auto& e = residents[i]->layout.extents[j];
            const auto start = d.base() + e.disk;
            Range r{start / 4096, (start + e.bytes - 1) / 4096 + 1};
            unsigned at = used;
            while (at && ranges[at - 1].first > r.first) {
                ranges[at] = ranges[at - 1];
                --at;
            }
            ranges[at] = r;
            ++used;
        }
    for (unsigned i = 0; i < used;) {
        auto r = ranges[i++];
        while (i < used && ranges[i].first <= r.end) {
            if (ranges[i].end > r.end)
                r.end = ranges[i].end;
            ++i;
        }
        while (r.first < r.end) {
            const auto pages =
                unsigned(r.end - r.first < cache::io_pages ? r.end - r.first : cache::io_pages);
            if (cache::has_dirty(*d.backing(), r.first, pages))
                if (auto error =
                        cache::writeback(*d.backing(), pages, d.epoch(), false, r.first, pages)
                            .error)
                    return error;
            auto error =
                cache::invalidate(*d.backing(), r.first, pages, d.epoch(), false, false, true);
            if (error == -TU_EBUSY) {
                cache::drain_readahead(*d.backing());
                error = cache::invalidate(*d.backing(), r.first, pages, d.epoch(), false, false,
                                          true);
            }
            if (error)
                return error;
            r.first += pages;
        }
    }
    return 0;
}

// One source and a contiguous logical range. Domain exclusion pins every
// resident; preflight prevents a partially retired batch on pin/dirty refusal.
long remove_pages(Resident* const* residents, unsigned count, bool replacement = false,
                  bool age = false) {
    storage_profile::Scope profile(storage_profile::Phase::file_retire_page, count * 4096);
    auto& s = *residents[0]->source;
    auto& d = *s.domain;
    const auto first = residents[0]->page;
    if (auto error = s.collect_writes(true))
        return error;
    for (unsigned i = 0; i < count; ++i)
        if (residents[i]->preparations)
            return -TU_EBUSY;
    const auto revoke = replacement ? user::FileRevoke::reclaim : user::FileRevoke::invalidate;
    if (auto error = user::revoke_file(s, first, count, revoke, age))
        return error;
    if (!s.dead && cache::has_dirty(s.cache, first, count)) {
        const auto window = replacement && count < cache::io_pages ? cache::io_pages : count;
        if (window > count)
            if (auto error = user::revoke_file(s, first, window, user::FileRevoke::write_protect))
                return error;
        if (auto error = cache::writeback(s.cache, window, 0, true, first, window).error)
            return error;
    }
    if (auto error = retire_physical_shadows(d, residents, count))
        return error;
    if (auto error = cache::invalidate(s.cache, first, count, 0, false, s.dead))
        return error;
    detach_many(residents, count);
    for (unsigned i = 0; i < count; ++i) {
        if (replacement)
            cache::evicted(s.cache, residents[i]->page);
        unlink_resident(*residents[i], true);
    }
    return 0;
}

long remove_page(Resident& resident, bool replacement = false, bool age = false) {
    auto* pointer = &resident;
    return remove_pages(&pointer, 1, replacement, age);
}
}

WriteBatch::~WriteBatch() {
    if (source || used)
        debug::panic("file-cache", "unfinished canonical reservation");
}

bool Source::pending_io() const {
    return (read_ahead && read_ahead->active) || (write_behind && write_behind->active);
}

long Source::collect_writes(bool wait, unsigned* completed) {
    if (!write_behind || !write_behind->active)
        return 0;
    storage_profile::Scope profile(storage_profile::Phase::file_write_complete);
    long error = 0;
    for (auto& w : write_behind->windows) {
        if (!w.active)
            continue;
        const auto result = w.error ? w.error : w.device.advance(wait);
        if (w.device.active())
            continue;
        const auto count = w.pages.count();
        for (unsigned i = 0; i < count; ++i) {
            --w.residents[i]->preparations;
            w.residents[i] = nullptr;
        }
        domain->pending_writes -= count;
        // Count only unchanged versions actually cleaned, not the number of
        // submitted pages: redirtied pages still need writeback and budget.
        const auto cleaned = w.pages.finish(result);
        if (completed)
            *completed += cleaned;
        // Driver submit owns a snapshot; this scratch never backs device DMA.
        // Even a quarantined driver ticket retains its own independent staging.
        if (!memory::release_scratch(w.snapshot))
            debug::panic("file-cache", "lost write snapshot storage");
        w.active = false;
        --write_behind->active;
        if (result && result != -TU_EAGAIN) {
            domain->writer->poison(result);
            error = result;
        }
    }
    if (!pending_io())
        cache::untrack_io(cache);
    return error;
}

void Source::schedule_writes() {
    storage_profile::Scope profile(storage_profile::Phase::file_write_prepare);
    const auto windows = unsigned(tuning::get(tuning::write_ahead_windows));
    if (!domain->writer || closed || relayout_pending || collect_writes(false) || !windows ||
        __atomic_load_n(&cache.failure, __ATOMIC_ACQUIRE))
        return;
    constexpr auto count = cache::write_io_pages;
    const auto limit = residency_limit();
    if (count > limit / 2 || __atomic_load_n(&cache.dirty_pages, __ATOMIC_ACQUIRE) < count)
        return;
    if (!write_behind) {
        auto* storage = memory::allocate(sizeof(WriteBehind));
        if (!storage)
            return;
        write_behind = new (storage) WriteBehind;
    }
    auto& d = *domain;
    auto& pipeline = *write_behind;
    for (unsigned slot = 0; slot < windows; ++slot) {
        auto& w = pipeline.windows[slot];
        if (w.active || d.pending_reads + d.pending_writes + count > limit / 2)
            continue;
        unsigned pending = 0;
        for (const auto& flight : pipeline.windows)
            if (flight.active)
                pending += flight.pages.count();
        if (__atomic_load_n(&cache.dirty_pages, __ATOMIC_ACQUIRE) < pending + count)
            break;
        if (user::revoke_file(*this, 0, UINT64_MAX, user::FileRevoke::write_protect) ||
            !cache::track_io(cache))
            break;
        w.snapshot = memory::acquire_scratch(count);
        if (!w.snapshot.base)
            break;
        const auto prepared = w.pages.prepare(cache, w.snapshot.base, count);
        if (prepared) {
            if (!memory::release_scratch(w.snapshot))
                debug::panic("file-cache", "write snapshot allocation rollback");
            break;
        }
        unsigned spans = 0, pinned = 0;
        long error = 0;
        for (unsigned i = 0; i < w.pages.count(); ++i) {
            auto* r = find(*this, w.pages.page(i));
            if (!r || !r->active) {
                error = -TU_EIO;
                break;
            }
            w.residents[i] = r;
            ++r->preparations;
            ++pinned;
            auto* data = static_cast<uint8_t*>(w.snapshot.base) + i * 4096;
            for (unsigned byte = r->valid; byte < 4096; ++byte)
                data[byte] = 0;
            for (unsigned j = 0; j < r->layout.count; ++j) {
                const auto& e = r->layout.extents[j];
                if (e.disk > d.length() || e.bytes > d.length() - e.disk) {
                    error = -TU_EIO;
                    break;
                }
                w.spans[spans++] = {d.base() + e.disk, data + e.offset, e.bytes};
            }
            if (error)
                break;
        }
        if (error) {
            for (unsigned i = 0; i < pinned; ++i) {
                --w.residents[i]->preparations;
                w.residents[i] = nullptr;
            }
            w.pages.finish(error);
            (void)memory::release_scratch(w.snapshot);
            d.writer->poison(error);
            break;
        }
        w.error = 0;
        w.active = true;
        ++pipeline.active;
        d.pending_writes += w.pages.count();
        if (spans)
            error = w.device.start(*d.backing(), w.spans, spans,
                                   unsigned(tuning::get(tuning::write_inflight)), d.epoch());
        if (error && !w.device.active())
            w.error = error;
        if (error || !spans)
            (void)collect_writes(true);
        if (error)
            break;
    }
    if (!pending_io())
        cache::untrack_io(cache);
}

void Source::collect_reads(uint64_t page, bool discard, bool wait) {
    if (!read_ahead || !read_ahead->active)
        return;
    auto& d = *domain;
    for (auto& w : read_ahead->windows) {
        if (!w.count || (page != UINT64_MAX && (page < w.first || page - w.first >= w.count)))
            continue;
        storage_profile::Scope profile(storage_profile::Phase::file_fill, w.count * 4096);
        // Cancellation is sticky across nonblocking collection. Releasing the
        // Domain between calls permits intervening fills and layout mutations.
        w.cancelled |= !w.pages.lock();
        w.cancelled |= discard || closed || w.generation != layout_ranges.generation();
        const auto error = w.device.advance(wait, w.cancelled);
        if (w.device.active()) {
            w.pages.unlock();
            continue;
        }
        bool valid = !w.cancelled && !error;
        if (valid)
            valid = !attach_many(w.residents, w.count);
        for (unsigned i = 0; i < w.count; ++i) {
            auto* resident = w.residents[i];
            --resident->preparations;
            if (valid) {
                resident->active = true;
            } else {
                unlink_resident(*resident); // No alias was installed on refusal.
            }
            w.residents[i] = nullptr;
        }
        d.pending_reads -= w.count;
        cache::completed_read(valid, error ? w.count : 0);
        w.pages.finish(valid);
        w.count = 0;
        --read_ahead->active;
    }
    if (!pending_io())
        cache::untrack_io(cache);
}

void Source::request_prefetch(uint64_t offset, uint64_t length) {
    if (enter && !try_enter_read)
        return;
    uint64_t token = 0;
    if (try_enter_read && try_enter_read(context, token))
        return;
    if (domain->gate.try_lock()) {
        if (!closed && offset < size) {
            const auto available = size - offset;
            const auto end = offset + (length && length < available ? length : available);
            const auto pages = end / 4096 + (end % 4096 != 0);
            const auto full_pages = size / 4096;
            cache::request_read_ahead(cache, offset / 4096,
                                      pages < full_pages ? pages : full_pages);
        }
        domain->unlock();
    }
    if (try_enter_read)
        leave(context, false, token);
}

bool Source::schedule_reads(uint64_t start, uint64_t end, bool eager) {
    storage_profile::Scope profile(storage_profile::Phase::file_read_prepare, end - start);
    const auto windows = unsigned(tuning::get(tuning::read_ahead_windows));
    if (!windows)
        return false;
    if (start >= end || start % 4096 || end % 4096)
        return true;
    const bool sequential = previous_read_end == start;
    previous_read_end = end;
    if (!sequential) {
        collect_reads(UINT64_MAX, true);
        if (read_ahead)
            read_ahead->horizon = end / 4096;
        if (!eager)
            return true;
    }
    const auto width = unsigned(tuning::get(tuning::readahead_pages));
    const auto limit = residency_limit();
    // Leave at least half the mount's residency available for ordinary demand.
    const auto eof = size / 4096;
    if (end / 4096 >= eof || !width || width > limit / 2 ||
        (domain->writer && __atomic_load_n(&domain->backing()->dirty_pages, __ATOMIC_ACQUIRE)))
        return true;
    if (!read_ahead) {
        auto* storage = memory::allocate(sizeof(ReadAhead));
        if (!storage)
            return true;
        read_ahead = new (storage) ReadAhead;
    }
    auto& d = *domain;
    auto& pipeline = *read_ahead;
    auto at = pipeline.horizon > end / 4096 ? pipeline.horizon : end / 4096;
    const auto target = end / 4096 + width * windows < eof ? end / 4096 + width * windows : eof;
    for (auto& w : pipeline.windows) {
        if (at >= target || d.pending_reads + d.pending_writes >= limit / 2)
            break;
        if (w.count)
            continue;
        while (at < target && find(*this, at))
            ++at;
        pipeline.horizon = at;
        unsigned count = 0;
        // Refill a full window, not the small amount consumed by this syscall.
        // A small target increment must not collapse 256-KiB flights to 64 KiB.
        while (count < width && at + count < eof && !find(*this, at + count))
            ++count;
        if (!count || count > limit / 2 - d.pending_reads - d.pending_writes)
            break;
        while (d.pages > limit - count)
            if (d.trim_one())
                return true;
        if (map_range(at, count, d.layouts) || !cache::track_io(cache))
            break;
        unsigned made = 0;
        for (; made < count; ++made) {
            auto* storage = resident_storage(d);
            if (!storage)
                break;
            auto* r = new (storage) Resident{this, at + made, d.layouts[made]};
            r->active = false;
            r->preparations = 1;
            w.residents[made] = r;
        }
        if (made != count || w.pages.prepare(cache, at, count)) {
            for (unsigned i = 0; i < made; ++i) {
                release_resident(d, *w.residents[i]);
                w.residents[i] = nullptr;
            }
            break;
        }
        unsigned spans = 0;
        bool valid = true;
        for (unsigned i = 0; i < count; ++i) {
            auto* r = w.residents[i];
            auto* output = static_cast<uint8_t*>(w.pages.data(i));
            if (tuning::get(tuning::read_zero_full)) {
                for (unsigned j = 0; j < 4096; ++j)
                    output[j] = 0;
            } else {
                r->layout.clear_holes(output);
            }
            for (unsigned j = 0; j < r->layout.count; ++j) {
                const auto& e = r->layout.extents[j];
                if (e.disk > d.length() || e.bytes > d.length() - e.disk) {
                    valid = false;
                    break;
                }
                w.spans[spans++] = {d.base() + e.disk, output + e.offset, e.bytes};
            }
            publish_resident(*r);
        }
        w.first = at;
        w.count = count;
        ++pipeline.active;
        w.cancelled = false;
        w.generation = layout_ranges.generation();
        d.pending_reads += count;
        cache::submitted_read(count);
        if (!valid ||
            (spans && w.device.start(*d.backing(), w.spans, spans,
                                     unsigned(tuning::get(tuning::read_inflight)), d.epoch()))) {
            collect_reads(at, true);
            break;
        }
        at += count;
        pipeline.horizon = at;
    }
    if (!pending_io())
        cache::untrack_io(cache);
    return true;
}

long WriteBatch::prepare(Source& s, const WritePage* replacement, unsigned count) {
    storage_profile::Scope profile(storage_profile::Phase::file_reserve, count * 4096);
    if (source || !replacement || !count || count > capacity || !s.domain->writer)
        return -TU_EINVAL;
    source = &s;
    input = replacement;
    auto& d = *s.domain;
    s.collect_reads();
    for (unsigned i = 0; i < count; ++i) {
        const auto& in = input[i];
        if (!in.layout.valid() || !in.valid || in.valid > 4096 ||
            in.page > uint64_t(INT64_MAX) / 4096)
            return -TU_EINVAL;
        for (unsigned j = 0; j < i; ++j)
            if (input[j].page == in.page)
                return -TU_EINVAL;
        auto* r = find(s, in.page);
        const bool created = !r;
        if (created) {
            while (d.pages >= residency_limit())
                if (auto error = d.trim_one())
                    return error;
            auto* storage = resident_storage(d);
            if (!storage)
                return -TU_ENOMEM;
            r = new (storage) Resident{&s, in.page, in.layout};
            r->active = false;
            // Domain-private until all ownership claims have been admitted.
            publish_resident(*r);
        } else if (!r->active)
            return -TU_EIO;
        auto& page = pages[used++];
        page.resident = r;
        page.created = created;
        ++r->preparations;
        if (!created && !r->layout.same_storage(in.layout)) {
            const bool releases_storage = !in.layout.preserves_storage(r->layout);
            if (releases_storage &&
                (in.valid >= r->valid || !in.layout.preserves_storage(r->layout, in.valid)))
                return -TU_EIO;
            if (!layout_change) {
                if (s.relayout_pending)
                    return -TU_EBUSY;
                if (auto error = s.collect_writes(true))
                    return error;
                s.relayout_pending = layout_change = true;
            }
            if (r->preparations != 1)
                return -TU_EBUSY;
            // Drain physical shadows before the old mask is withdrawn. Any
            // neighboring metadata remains subject to ordinary writeback.
            if (releases_storage)
                if (auto error = retire_physical_shadows(d, &r, 1))
                    return error;
            auto* storage = resident_storage(d);
            if (!storage)
                return -TU_ENOMEM;
            page.replacement = new (storage) Resident{&s, in.page, in.layout};
            page.replacement->active = false;
            page.replacement->preparations = 1;
        }
    }
    Resident* staged[capacity];
    Resident* previous[capacity];
    unsigned new_count = 0;
    for (unsigned i = 0; i < used; ++i)
        if (pages[i].created || pages[i].replacement) {
            auto& page = pages[i];
            previous[new_count] = page.replacement ? page.resident : nullptr;
            staged[new_count++] = page.replacement ? page.replacement : page.resident;
        }
    if (auto error = attach_many(staged, new_count, layout_change ? previous : nullptr))
        return error;
    uint64_t indices[capacity];
    cache::ReplacementPin* pins[capacity];
    for (unsigned i = 0; i < count; ++i) {
        indices[i] = input[i].page;
        pins[i] = &pages[i].pin;
    }
    const auto limit = unsigned(tuning::get(tuning::page_batch_pages));
    for (unsigned at = 0; at < count;) {
        const auto n = count - at < limit ? count - at : limit;
        for (;;) {
            const auto error = cache::prepare_replacements(s.cache, indices + at, pins + at, n);
            if (!error)
                break;
            if (error != -TU_EAGAIN)
                return error;
            if (auto progress = d.trim_one())
                return progress;
        }
        at += n;
    }
    return 0;
}

long WriteBatch::publish() {
    if (!source || !used)
        return -TU_EINVAL;
    cache::ReplacementPin* pins[capacity];
    const void* data[capacity];
    for (unsigned i = 0; i < used; ++i) {
        pins[i] = &pages[i].pin;
        data[i] = input[i].data;
    }
    if (auto error = cache::publish_replacements(source->cache, pins, data, used))
        return error;
    for (unsigned i = 0; i < used; ++i) {
        auto& page = pages[i];
        if (auto* replacement = page.replacement) {
            replacement->valid = input[i].valid;
            replace_resident(*page.resident, *replacement);
            page.resident = replacement;
            page.replacement = nullptr;
            page.created = true; // Retire superseded physical shadows at finish.
        }
        pages[i].resident->valid = input[i].valid;
        // Backing publication excludes physical writeback while masks change.
        __atomic_store_n(&pages[i].resident->active, true, __ATOMIC_RELEASE);
    }
    return 0;
}

void WriteBatch::finish() {
    if (!source)
        return;
    auto& d = *source->domain;
    cache::ReplacementPin* pins[capacity];
    for (unsigned i = 0; i < used; ++i)
        pins[i] = &pages[i].pin;
    cache::release_replacements(pins, used);
    for (unsigned i = 0; i < used; ++i) {
        auto& page = pages[i];
        if (page.replacement) {
            detach(*page.replacement);
            release_resident(d, *page.replacement);
            page.replacement = nullptr;
        }
        auto* r = page.resident;
        --r->preparations;
        if (page.created && !r->active) {
            if (cache::invalidate(source->cache, r->page, 1, 0, false, true))
                debug::panic("file-cache", "private replacement retirement");
            unlink_resident(*r);
        } else if (page.created) {
            for (unsigned e = 0; e < r->layout.count; ++e) {
                const auto& extent = r->layout.extents[e];
                const auto begin = d.base() + extent.disk, end = begin + extent.bytes;
                for (auto p = begin / 4096; p <= (end - 1) / 4096; ++p)
                    if (d.owned_mask(p) == 255)
                        (void)cache::invalidate(*d.backing(), p, 1, d.epoch(), false, true);
            }
        }
        page.resident = nullptr;
        page.created = false;
    }
    if (layout_change)
        source->relayout_pending = false;
    source->schedule_writes();
    source = nullptr;
    input = nullptr;
    used = 0;
    layout_change = false;
}

cache::Object* Domain::backing() const {
    return writer ? writer->backing_ : reader->backing_;
}

uint64_t Domain::base() const {
    return writer ? writer->extent_.offset : reader->extent_.offset;
}

uint64_t Domain::epoch() const {
    return writer ? writer->owner_ : reader ? reader->owner_ : 0;
}

void Domain::lock() {
    if (gate.try_lock())
        return;
    const auto start = tuning::get(tuning::domain_profile) ? clock::now() : 0;
    if (!gate.lock())
        debug::panic("file-cache", "invalid domain context");
    if (start)
        tuning::domain_wait(clock::now() - start);
}

void Domain::unlock() {
    gate.unlock();
}

void Domain::lock_shared(unsigned& token) {
    if (!gate.lock_shared(token))
        debug::panic("file-cache", "invalid shared domain context");
    tuning::domain_reader(__atomic_add_fetch(&readers, 1u, __ATOMIC_RELAXED));
}

void Domain::unlock_shared(unsigned token) {
    __atomic_sub_fetch(&readers, 1u, __ATOMIC_RELAXED);
    gate.unlock_shared(token);
}

Domain::~Domain() {
    trim_descriptors(*this);
    if (sources || writable_sources || dirty_sources.first || resident || oldest)
        debug::panic("file-cache", "live domain destruction");
    if (writer && writer->backing_) {
        auto& b = *backing();
        if (!b.writeback.lock())
            debug::panic("file-cache", "domain detach context");
        if (writer->volume_)
            partition::volume_domain(*writer->volume_, nullptr);
        else {
            b.owned_sectors = nullptr;
            b.mask_context = nullptr;
        }
        b.writeback.unlock();
        writer->files = nullptr;
    }
}

void Domain::bind(partition::WritableView& view, thread::Mutex& reservation) {
    writer = &view;
    mutations = &reservation;
    view.files = this;
    auto& b = *backing();
    if (!b.writeback.lock())
        debug::panic("file-cache", "domain bind context");
    if (view.volume_)
        partition::volume_domain(*view.volume_, this);
    else {
        if (b.mask_context)
            debug::panic("file-cache", "duplicate writable domain");
        b.mask_context = this;
        b.owned_sectors = [](void* p, uint64_t page) {
            return static_cast<Domain*>(p)->owned_mask(page);
        };
    }
    b.writeback.unlock();
}

void Domain::bind(const partition::ReadOnlyView& view, thread::Mutex& reservation) {
    reader = &view;
    mutations = &reservation;
}

unsigned Domain::owned_mask(uint64_t page) {
    LockedIrq guard(alias_lock);
    unsigned mask = 0;
    for (auto* a = first_alias(*this, page); a; a = a->next)
        if (__atomic_load_n(&a->resident->active, __ATOMIC_ACQUIRE))
            mask |= a->ownership.mask;
    return mask;
}

long Domain::raw_read(uint64_t offset, void* output, size_t bytes) {
    // Read physical bytes before installing the logical ownership masks. The
    // caller retains layout stability through domain or inode admission.
    return writer ? cache::read(*backing(), base() + offset, output, bytes, epoch(),
                                base() + writer->extent_.bytes)
                  : reader->read(offset, output, bytes);
}

long Domain::raw_write(uint64_t offset, const void* input, size_t bytes) {
    if (!writer)
        return -TU_EROFS;
    auto error = cache::device_io(*backing(), base() + offset, const_cast<void*>(input), bytes,
                                  true, epoch());
    if (error && error != -TU_EAGAIN)
        writer->poison(error);
    return error;
}

// All writable shared PTEs originate from Source::writable under the same
// exclusive domain admission. Fork inherits an existing mapping and revocation
// visits its reverse maps. Partial revocations conservatively retain membership.
static void forget_writable(Source& s) {
    if (s.writable_link) {
        *s.writable_link = s.writable_next;
        if (s.writable_next)
            s.writable_next->writable_link = s.writable_link;
        s.writable_link = nullptr;
        s.writable_next = nullptr;
    }
}

long Domain::revoke_writers() {
    while (auto* s = writable_sources) {
        if (auto error = user::revoke_file(*s, 0, UINT64_MAX, user::FileRevoke::write_protect))
            return error;
        forget_writable(*s);
    }
    return 0;
}

long Domain::sync() {
    for (auto* source = sources; source; source = source->next) {
        if (auto error = source->collect_writes(true))
            return error;
        source->collect_reads(UINT64_MAX, true);
    }
    if (auto error = revoke_writers())
        return error;
    for (auto* s = sources; s; s = s->next)
        if (s->cache.dirty_pages) {
            const auto error =
                metadata_dependencies
                    ? cache::writeback(s->cache, cache::maximum_capacity, 0, true).error
                    : cache::flush_held(s->cache);
            if (error)
                return error;
        }
    long error = 0;
    if (writer) {
        if (metadata_dependencies) {
            error = cache::writeback(*backing(), cache::maximum_capacity, epoch()).error;
            if (!error)
                error = cache::fence(*backing(), epoch());
        } else {
            error = cache::flush(*backing(), epoch());
        }
    }
    if (!error) {
        full_sync_required = false;
        for (auto* s = sources; s; s = s->next)
            s->sync_ranges.clear();
    }
    return error;
}

cache::WritebackResult Domain::writeback(unsigned maximum) {
    auto* media = backing();
    const bool physical = __atomic_load_n(&media->dirty_pages, __ATOMIC_ACQUIRE) != 0;
    if (!physical || !prefer_physical) {
        if (auto* object = cache::next_dirty(dirty_sources)) {
            prefer_physical = true;
            auto& file = *static_cast<Source*>(object->context);
            if (auto error =
                    user::revoke_file(file, 0, UINT64_MAX, user::FileRevoke::write_protect))
                return {error, 0};
            return cache::writeback(*object, maximum, 0, true);
        }
    }
    if (!physical)
        return {};
    prefer_physical = false;
    return cache::writeback(*media, maximum, epoch());
}

long Domain::reserve(unsigned count) {
    // Bounded completion batches replace a whole-filesystem persistence drain.
    // The caller owns the domain, so admitted writes cannot outrun this progress.
    for (unsigned attempt = 0; attempt <= cache::budget(); ++attempt) {
        const auto error = cache::begin_publication(*backing(), count, epoch());
        if (error != -TU_EAGAIN)
            return error;
        const auto progress = writeback(unsigned(tuning::get(tuning::writeback_pages)));
        if (progress.error || !progress.pages)
            return progress.error ? progress.error : error;
    }
    return -TU_EAGAIN;
}

long Domain::trim_one(Source* except) {
    const auto before = cache::budget();
    cache::grow_for_demand();
    if (before < cache::budget() && pages < residency_limit())
        return 0;
    // Cold pages yield first. Repeated hits earn a second aging pass; managed
    // PTE pins must be revoked before explicit cache invalidation. A bounded
    // third pass handles an entirely hot domain.
    for (unsigned pass = 0; pass < 3; ++pass)
        for (auto* candidate = oldest; candidate; candidate = candidate->domain_previous)
            if (candidate->source != except &&
                cache::cold(candidate->source->cache, candidate->page)) {
                Resident* batch[cache::io_pages]{candidate};
                unsigned count = 1;
                const auto limit = unsigned(tuning::get(tuning::page_batch_pages));
                // Age the entire bounded lookahead, even after a hot neighbor
                // closes the eligible prefix. Stopping at that first neighbor
                // perpetually ages just one page ahead of sequential reclaim.
                // Only already-cold contiguous pages join this retirement.
                bool prefix = true;
                for (unsigned ahead = 1; ahead < limit; ++ahead) {
                    auto* next = find(*candidate->source, candidate->page + ahead);
                    if (!next)
                        break;
                    const bool eligible =
                        !next->preparations && cache::cold(candidate->source->cache, next->page);
                    prefix &= eligible;
                    if (prefix)
                        batch[count++] = next;
                }
                auto error = remove_pages(batch, count, true, pass < 2);
                if ((error == -TU_EAGAIN || error == -TU_EBUSY) && count > 1)
                    error = remove_page(*candidate, true, pass < 2);
                if (error != -TU_EAGAIN && error != -TU_EBUSY)
                    return error;
            }
    return -TU_EAGAIN;
}

static long route(Domain& d, uint64_t offset, void* data, size_t bytes, bool write) {
    auto* pointer = static_cast<uint8_t*>(data);
    while (bytes) {
        const auto absolute = d.base() + offset;
        auto* a = alias(d, absolute / 512); // Domain gate pins the entire alias graph.
        const unsigned within = absolute % 512;
        auto amount = size_t(512 - within);
        if (amount > bytes)
            amount = bytes;
        cache::Object* object = a ? &a->resident->source->cache : d.backing();
        const auto at =
            a ? a->resident->page * 4096 + a->ownership.offsets[(absolute / 512) % 8] * 512 + within
              : absolute;
        // Coalesce identical owners/offsets, retaining the existing range-I/O path.
        while (amount < bytes && amount < 65536) {
            auto* next = alias(d, (absolute + amount) / 512);
            if (a ? (!next || next->resident->source != a->resident->source ||
                     next->resident->page * 4096 +
                             next->ownership.offsets[((absolute + amount) / 512) % 8] * 512 !=
                         at + amount)
                  : next != nullptr)
                break;
            auto extra = bytes - amount < 512 ? bytes - amount : 512;
            amount += extra;
        }
        const auto error = write ? cache::store(*object, at, pointer, amount, a ? 0 : d.epoch())
                                 : cache::read(*object, at, pointer, amount, a ? 0 : d.epoch());
        if (error)
            return error;
        offset += amount;
        pointer += amount;
        bytes -= amount;
    }
    return 0;
}

long Domain::route_read(uint64_t offset, void* out, size_t bytes) {
    return route(*this, offset, out, bytes, false);
}

long Domain::route_write(uint64_t offset, const void* in, size_t bytes) {
    return route(*this, offset, const_cast<void*>(in), bytes, true);
}

void Source::initialize(Domain& d, vfs::Node& n, void* c, uint64_t length,
                        long (*map)(void*, uint64_t, Layout&),
                        long (*admit)(void*, uint64_t, const uint8_t*, size_t)) {
    domain = &d;
    node = &n;
    context = c;
    size = length;
    layout = map;
    admit_write = admit;
    cache.writable = d.writer != nullptr;
    cache.managed = true;
    cache.budget_parent = d.writer ? d.backing() : nullptr;
    cache.local_dirty = d.writer ? &d.dirty_sources : nullptr;
    cache.read = fill;
    cache.read_pages = fill_pages;
    cache.max_io_pages = cache::io_pages;
    cache.max_write_pages = cache::write_io_pages;
    cache.collect_async_io = [](void* p) {
        auto& s = *static_cast<Source*>(p);
        uint64_t token = 0;
        if (s.enter && !s.try_enter_read)
            return false;
        if (s.try_enter_read && s.try_enter_read(s.context, token))
            return false;
        if (!s.domain->gate.try_lock()) {
            if (s.try_enter_read)
                s.leave(s.context, false, token);
            return false;
        }
        s.collect_reads(UINT64_MAX, false, false);
        (void)s.collect_writes(false);
        s.domain->unlock();
        if (s.try_enter_read)
            s.leave(s.context, false, token);
        return true;
    };
    cache.drain_async_write = [](void* p, unsigned& completed) {
        return static_cast<Source*>(p)->collect_writes(true, &completed);
    };
    cache.observe_async_read = [](void* p, uint64_t start, uint64_t end, bool eager) {
        return static_cast<Source*>(p)->schedule_reads(start, end, eager);
    };
    cache.prepare_read_ahead = [](void* p, unsigned count) {
        auto& s = *static_cast<Source*>(p);
        auto& d = *s.domain;
        const auto limit = residency_limit();
        if (count > limit ||
            (d.writer && __atomic_load_n(&d.backing()->dirty_pages, __ATOMIC_ACQUIRE)))
            return false;
        while (d.pages > limit - count) {
            // Never force writeback or revoke a live mapping for speculation.
            auto* candidate = d.oldest;
            while (candidate &&
                   (candidate->source->cache.mappings.count() ||
                    __atomic_load_n(&candidate->source->cache.dirty_pages, __ATOMIC_ACQUIRE)))
                candidate = candidate->domain_previous;
            if (!candidate)
                return false;
            Resident* batch[cache::io_pages]{candidate};
            unsigned used = 1;
            const auto maximum = unsigned(tuning::get(tuning::page_batch_pages));
            const auto needed = d.pages - (limit - count);
            while (used < maximum && used < needed) {
                auto* next = find(*candidate->source, candidate->page + used);
                if (!next || next->preparations)
                    break;
                batch[used++] = next;
            }
            auto error = remove_pages(batch, used, true);
            if ((error == -TU_EAGAIN || error == -TU_EBUSY) && used > 1)
                error = remove_page(*candidate, true);
            if (error)
                return false;
        }
        return true;
    };
    cache.enter_read_ahead = [](void* p, uint64_t generation, uint64_t first, unsigned count,
                                uint64_t& token) -> long {
        auto& s = *static_cast<Source*>(p);
        // Ext2 has independent preparation outside the domain, so its inode lease
        // is mandatory. Legacy FAT32 mutations retain the domain for the edit.
        if (s.enter && !s.try_enter_read)
            return -TU_EAGAIN;
        if (s.try_enter_read)
            if (auto error = s.try_enter_read(s.context, token))
                return error;
        if (!s.domain->gate.try_lock()) {
            if (s.try_enter_read)
                s.leave(s.context, false, token);
            return -TU_EAGAIN;
        }
        const auto limit = residency_limit();
        if (s.closed || generation != __atomic_load_n(&s.cache.read_generation, __ATOMIC_ACQUIRE) ||
            first >= s.size / 4096 || count > s.size / 4096 - first || count > limit ||
            s.domain->pages > limit - count) {
            s.domain->unlock();
            if (s.try_enter_read)
                s.leave(s.context, false, token);
            return -TU_EAGAIN;
        }
        return 0;
    };
    cache.leave_read_ahead = [](void* p, uint64_t token) {
        auto& s = *static_cast<Source*>(p);
        s.domain->unlock();
        if (s.try_enter_read)
            s.leave(s.context, false, token);
    };
    cache.completion_clean = true;
    cache.write = write_page;
    cache.write_pages = write_pages;
    cache.flush = [](void* p) -> long {
        auto& s = *static_cast<Source*>(p);
        const auto error = cache::device_flush(*s.domain->backing(), s.domain->epoch());
        if (error && error != -TU_EAGAIN)
            s.domain->writer->poison(error);
        return error;
    };
    cache.enter_flush = [](void* p, bool background) -> long {
        auto& s = *static_cast<Source*>(p);
        if (background ? !s.domain->gate.try_lock() : !s.domain->gate.lock())
            return -TU_EAGAIN;
        const auto error =
            s.closed ? -TU_EAGAIN
                     : user::revoke_file(s, 0, UINT64_MAX, user::FileRevoke::write_protect);
        if (error)
            s.domain->unlock();
        return error;
    };
    cache.leave_flush = [](void* p) { static_cast<Source*>(p)->domain->unlock(); };
    cache.reclaim_page = [](void* p, uint64_t page, bool age) {
        auto& s = *static_cast<Source*>(p);
        if (!s.domain->gate.try_lock())
            return false;
        auto* r = find(s, page);
        const bool existed = r != nullptr;
        if (r && !r->active)
            s.collect_reads(page, true);
        r = find(s, page);
        const auto ok = !s.closed && existed && (!r || !remove_page(*r, true, age));
        trim_descriptors(*s.domain);
        s.domain->unlock();
        return ok;
    };
    previous_link = &d.sources;
    next = d.sources;
    if (next)
        next->previous_link = &this->next;
    d.sources = this;
}

long Source::warm_demand(uint64_t page, unsigned maximum) {
    if (!enter)
        return -TU_EAGAIN;
    if (closed || page >= size / 4096 + bool(size % 4096))
        return -TU_ENXIO;
    const auto probe = [&]() {
        cache::Lease hit;
        return cache::acquire_resident(cache, page, hit);
    };
    auto error = probe();
    if (error != -TU_EAGAIN)
        return error;

    auto& d = *domain;
    constexpr unsigned width = 16; // One buffered read, never cross a fill lane.
    auto& lane = d.demand_gates[((uintptr_t(this) >> 6) ^ (page / width)) % 64];
    if (!lane.lock())
        return -TU_EINTR;

    struct Finish {
        thread::Mutex& lane;
        memory::ScratchAllocation scratch{};

        ~Finish() {
            if (scratch.base)
                memory::release_scratch(scratch);
            lane.unlock();
        }
    } finish{lane};

    error = probe();
    if (error != -TU_EAGAIN)
        return error;

    struct Plan {
        Layout layouts[width];
        block::ReadSpan spans[width * 8];
        Resident* residents[width];
    };

    unsigned count = width - unsigned(page % width);
    if (count > maximum)
        count = maximum;
    const auto remaining_pages = size / 4096 + bool(size % 4096) - page;
    if (count > remaining_pages)
        count = unsigned(remaining_pages);
    finish.scratch = memory::acquire_scratch(count + (sizeof(Plan) + 4095) / 4096);
    if (!finish.scratch.base)
        return -TU_EAGAIN; // Retry with the prepaid, domain-serialized fill storage.
    auto* data = static_cast<uint8_t*>(finish.scratch.base);
    auto& plan = *new (data + count * 4096) Plan{};

    d.lock();
    const auto generation = layout_ranges.generation();
    const auto limit = residency_limit();
    unsigned missing = 0;
    while (missing < count && uint64_t(d.pages) + missing < limit && !find(*this, page + missing))
        ++missing;
    count = missing;
    error = count ? map_range(page, count, plan.layouts) : -TU_EAGAIN;
    d.unlock();
    if (error)
        return error;

    // The inode/lifecycle reader excludes storage reuse. Leave dirty physical
    // slices to the serialized coherent fill. Only clean data uses the parallel
    // plan, which cannot consume the device's reserved progress slots.
    unsigned spans = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto* out = data + i * 4096;
        const auto& layout = plan.layouts[i];
        layout.clear_holes(out);
        for (unsigned j = 0; j < layout.count; ++j) {
            const auto& e = layout.extents[j];
            if (e.disk > d.length() || e.bytes > d.length() - e.disk)
                return -TU_EIO;
            const auto absolute = d.base() + e.disk;
            if (cache::has_dirty(*d.backing(), absolute / 4096,
                                 unsigned((absolute % 4096 + e.bytes + 4095) / 4096)))
                return -TU_EAGAIN;
            plan.spans[spans++] = {absolute, out + e.offset, e.bytes};
        }
    }
    if (spans) {
        cache::submitted_read(count, false);
        error = cache::device_read_ranges(*d.backing(), plan.spans, spans,
                                          unsigned(tuning::get(tuning::read_inflight)), d.epoch(),
                                          cache::ReadAdmission::parallel);
        if (error)
            return error;
    }
    const auto valid = size - page * 4096;
    if (valid < count * 4096)
        __builtin_memset(data + valid, 0, count * 4096 - valid);

    d.lock();
    error = probe(); // Another path can publish during I/O.
    if (error == -TU_EAGAIN && generation == layout_ranges.generation() &&
        uint64_t(d.pages) + count <= residency_limit()) {
        unsigned n = 0;
        while (n < count && !find(*this, page + n))
            ++n;
        count = n;
        cache::ReadBatch fill;
        error = count ? fill.prepare(cache, page, count) : -TU_EAGAIN;
        if (!error) {
            error = fill.lock() ? 0 : -TU_EAGAIN;
            unsigned prepared = 0;
            while (!error && prepared < count) {
                auto* storage = resident_storage(d);
                if (!storage) {
                    error = -TU_ENOMEM;
                    break;
                }
                auto* r = new (storage) Resident{this, page + prepared, plan.layouts[prepared]};
                const auto tail = valid - prepared * 4096;
                r->valid = tail < 4096 ? unsigned(tail) : 4096;
                plan.residents[prepared++] = r;
            }
            if (!error)
                error = attach_many(plan.residents, count);
            for (unsigned i = 0; i < prepared; ++i) {
                if (error)
                    release_resident(d, *plan.residents[i]);
                else {
                    x86::copy_ram(fill.data(i), data + i * 4096, 4096);
                    publish_resident(*plan.residents[i]);
                }
            }
            fill.finish(!error);
        }
    }
    d.unlock();
    return error;
}

long Source::acquire(uint64_t page, cache::Lease& lease) {
    collect_reads(page);
    if (closed || page > UINT64_MAX / 4096 || page * 4096 >= size)
        return -TU_ENXIO;
    auto error = cache::acquire(cache, page, lease);
    for (unsigned retries = 0; error == -TU_EAGAIN && retries < 4; ++retries) {
        if (domain->trim_one())
            break;
        error = cache::acquire(cache, page, lease);
    }
    return error;
}

long Source::map_range(uint64_t first, unsigned count, Layout* output) {
    if (!output || !count || count > cache::io_pages || first > UINT64_MAX / 4096 ||
        first >= (size / 4096 + bool(size % 4096)) ||
        count > (size / 4096 + bool(size % 4096)) - first)
        return -TU_EINVAL;
    if (range && tuning::get(tuning::range_mapping)) {
        const auto end = (size / 4096 + bool(size % 4096)) * 4096;
        for (unsigned i = 0; i < count; ++i) {
            auto& page = output[i];
            page = {};
            const auto base = (first + i) * 4096;
            for (unsigned at = 0; at < 4096;) {
                Range mapped;
                const auto maximum = end - (base + at) < 65536 ? end - (base + at) : 65536;
                if (auto error = layout_ranges.resolve(context, range, base + at, maximum, mapped))
                    return error;
                const auto bytes = unsigned(mapped.bytes < 4096 - at ? mapped.bytes : 4096 - at);
                if (!mapped.hole) {
                    if (page.count == 8)
                        return -TU_EIO;
                    page.extents[page.count++] = {mapped.disk, at, bytes};
                }
                at += bytes;
            }
            if (!page.valid())
                return -TU_EIO;
        }
        return 0;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (auto error = layout(context, first + i, output[i]))
            return error;
        if (!output[i].valid())
            return -TU_EIO;
    }
    return 0;
}

long Source::prepare_write(uint64_t offset, size_t bytes, WritePolicy policy) {
    const bool replace_full = policy != WritePolicy::byte_edit;
    if (offset > INT64_MAX || bytes > INT64_MAX - offset)
        return -TU_EFBIG;
    if (!bytes)
        return 0;
    const auto first = offset / 4096, last = (offset + bytes - 1) / 4096;
    if (policy == WritePolicy::replace_in_place && offset == size && last - first <= cache::io_pages) {
        // No layout reader may publish an old EOF proof. A writeback snapshot
        // of sectors whose ownership stays fixed can finish by dirty version.
        collect_reads(UINT64_MAX, true);
        invalidate_layout();
        cache::cancel_readahead(cache);
        return 0;
    }
    bool relayout = offset > size || bytes > size - offset;
    for (auto page = first; !relayout && page <= last; ++page) {
        Layout result;
        if (auto error = map_range(page, 1, &result))
            return error;
        unsigned covered = 0;
        for (unsigned i = 0; i < result.count && result.extents[i].offset == covered; ++i)
            covered += result.extents[i].bytes;
        const auto valid = size - page * 4096 < 4096 ? size - page * 4096 : 4096;
        relayout = covered < valid;
    }
    if (relayout) {
        if (policy == WritePolicy::replace_in_place) {
            collect_reads(UINT64_MAX, true);
            invalidate_layout();
            cache::cancel_readahead(cache);
            return 0;
        }
        // A sparse extension can also zero the former EOF tail. Preserve every
        // earlier page, but withdraw that tail before publishing its new bytes.
        const auto begin = offset > size ? size / 4096 : first;
        return retire_range(begin, last - begin + 1);
    }
    for (auto page = first; page <= last; ++page) {
        // Complete pages need no old bytes. No new contents or ownership become
        // visible here: the transactional backend may still reject the write.
        if (replace_full && offset <= page * 4096 && offset + bytes >= (page + 1) * 4096)
            continue;
        // Preparation still preserves old bytes and mapping identity, but cold
        // overwrites must not issue one device read per 4-KiB page. Use the same
        // bounded, fallible range warming as ordinary reads; acquire remains the
        // authoritative demand fallback after a refused or failed speculative fill.
        if (!replace_full && (page - first) % cache::io_pages == 0) {
            const auto remaining = last - page + 1;
            warm_run(*this, page,
                     unsigned(remaining < cache::io_pages ? remaining : cache::io_pages));
        }
        cache::Lease lease;
        if (auto error = acquire(page, lease))
            return error;
    }
    return 0;
}

namespace {
// Demand warming reserves residency before acquiring any range contents lock.
// Existing pages use ordinary acquire; speculation never evicts useful demand.
void warm_run(Source& source, uint64_t first, unsigned maximum) {
    auto& domain = *source.domain;
    const auto pages = source.size / 4096 + bool(source.size % 4096);
    if (first >= pages)
        return;
    if (maximum > pages - first)
        maximum = unsigned(pages - first);
    if (maximum < 2 || maximum > residency_limit())
        return;
    for (unsigned i = 0; i < maximum; ++i)
        if (find(source, first + i))
            return;
    while (domain.pages > residency_limit() - maximum)
        if (domain.trim_one())
            return;
    (void)cache::warm(source.cache, first, maximum);
}
}

long Source::read_resident(uint64_t offset, void* output, size_t bytes, bool fill_misses) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::file_copy, bytes);
    if (closed || offset > size || bytes > size - offset)
        return -TU_EINVAL;
    auto* out = static_cast<uint8_t*>(output);
    while (bytes) {
        cache::Lease lease;
        auto error = cache::acquire_resident(cache, offset / 4096, lease);
        if (error == -TU_EAGAIN && fill_misses) {
            const auto count = unsigned((offset % 4096 + bytes + 4095) / 4096);
            error = warm_demand(offset / 4096, count);
            if (!error)
                error = cache::acquire_resident(cache, offset / 4096, lease);
        }
        if (error)
            return error;
        const auto within = unsigned(offset % 4096);
        const auto amount = bytes < 4096 - within ? bytes : 4096 - within;
        x86::copy_ram(out, lease.data() + within, amount);
        offset += amount;
        out += amount;
        bytes -= amount;
    }
    return 0;
}

long Source::read(uint64_t offset, void* output, size_t bytes, unsigned advice) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::file_copy, bytes);
    if (offset > size || bytes > size - offset)
        return -TU_EINVAL;
    auto* out = static_cast<uint8_t*>(output);
    const auto start = offset, end = offset + bytes;
    uint64_t warmed_end = 0;
    while (bytes) {
        const auto first = offset / 4096;
        if (first >= warmed_end) {
            const auto requested = (offset % 4096 + bytes + 4095) / 4096;
            const auto count = unsigned(requested < cache::io_pages ? requested : cache::io_pages);
            warm_run(*this, first, count);
            warmed_end = first + count;
        }
        cache::Lease page;
        if (auto error = acquire(offset / 4096, page))
            return error;
        const auto within = unsigned(offset % 4096);
        const auto amount = bytes < 4096 - within ? bytes : 4096 - within;
        // Both spans are pinned kernel RAM. Keep ordinary kernel code GPR-only
        // while selecting the qualified ERMS/FSRM copy implementation.
        // Explicit per-inode admission lets ext2 copy resident bytes without
        // retaining the filesystem-wide alias gate. Release the contents lease
        // before reacquiring that gate: eviction may be waiting for this page.
        if (enter)
            domain->unlock();
        x86::copy_ram(out, page.data() + within, amount);
        if (enter) {
            page.reset();
            domain->lock();
        }
        out += amount;
        offset += amount;
        bytes -= amount;
    }
    if (advice != TU_FADV_RANDOM)
        cache::observe_read(cache, start, end, size / 4096 * 4096, 0,
                           advice == TU_FADV_SEQUENTIAL);
    return 0;
}

long Source::writable(uint64_t page, cache::FramePin& pin) {
    if (!admit_write || !domain->writer)
        return -TU_EROFS;
    cache::Lease lease;
    if (auto error = acquire(page, lease))
        return error;
    for (unsigned i = 0; i < 4096; ++i)
        domain->admission[i] = lease.data()[i];
    lease.reset();
    const auto bytes = size - page * 4096 < 4096 ? size - page * 4096 : 4096;
    // Admission clears privilege bits and allocates holes before a writable PTE.
    // It may withdraw this page's extents; no cache lease survives the callback.
    if (auto error = admit_write(context, page * 4096, domain->admission, bytes))
        return error;
    // Hole allocation can leave physical data/metadata dirty. Fill and pin the
    // new canonical page before taking physical publication: a fill may flush
    // those physical bytes and must not recursively acquire its publication lock.
    cache::FramePin resident;
    if (auto error = acquire(page, lease))
        return error;
    if (!lease.pin_frame(resident))
        return -TU_EIO;
    lease.reset();
    if (auto error = domain->reserve(1))
        return error;
    const auto error = acquire(page, lease);
    const bool ok = !error && lease.writable() && lease.pin_frame(pin);
    if (ok && !writable_link) {
        writable_next = domain->writable_sources;
        writable_link = &domain->writable_sources;
        if (writable_next)
            writable_next->writable_link = &this->writable_next;
        domain->writable_sources = this;
    }
    cache::end_publication(*domain->backing());
    return error ? error : ok ? 0 : -TU_EIO;
}

long Source::retire_range(uint64_t first, uint64_t count) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::file_retire, 0);
    if (count > UINT64_MAX - first)
        return -TU_EINVAL;
    if (!count)
        return 0;
    if (auto error = collect_writes(true))
        return error;
    collect_reads(UINT64_MAX, true);
    invalidate_layout();            // Before any fallible retirement or backend layout edit.
    cache::cancel_readahead(cache); // Queued mappings cannot survive storage reuse.
    const auto limit = unsigned(tuning::get(tuning::page_batch_pages));
    Resident* batch[cache::io_pages];
    if (count <= 512) {
        for (uint64_t at = first; at - first < count;) {
            unsigned n = 0;
            while (n < limit && at + n - first < count && (batch[n] = find(*this, at + n)))
                ++n;
            if (n) {
                if (auto error = remove_pages(batch, n))
                    return error;
                at += n;
            } else {
                ++at;
            }
        }
        return 0;
    }
    // Insertion normally makes this list descend through a streaming file.
    // Only merge contiguous neighbors; other orders retain bounded scalar work.
    for (auto* page = pages; page;) {
        auto* next = page->next;
        if (page->page >= first && page->page - first < count) {
            unsigned n = 1;
            batch[0] = page;
            while (n < limit && next && page->page >= n && next->page == page->page - n &&
                   next->page >= first) {
                batch[n++] = next;
                next = next->next;
            }
            for (unsigned i = 0; i < n / 2; ++i) {
                auto* swap = batch[i];
                batch[i] = batch[n - 1 - i];
                batch[n - 1 - i] = swap;
            }
            if (auto error = remove_pages(batch, n))
                return error;
        }
        page = next;
    }
    return 0;
}

long Source::prepare_truncate(uint64_t new_size, bool& resident_boundary) {
    resident_boundary = false;
    if (new_size <= size) {
        const auto first_discarded = new_size / 4096 + bool(new_size % 4096);
        if (auto error = retire_range(first_discarded, UINT64_MAX - first_discarded))
            return error;
        if (new_size < size && new_size % 4096) {
            const auto* boundary = find(*this, new_size / 4096);
            resident_boundary = boundary && boundary->active;
        }
        return 0;
    }
    collect_reads(UINT64_MAX, true);
    invalidate_layout();
    cache::cancel_readahead(cache);
    if (size % 4096) {
        const auto* boundary = find(*this, size / 4096);
        resident_boundary = boundary && boundary->active;
    }
    return 0;
}

long Source::discard() {
    return retire_range(0, UINT64_MAX);
}

uint64_t Domain::length() const {
    return writer ? writer->extent_.bytes : reader ? reader->extent_.bytes : 0;
}

long Source::sync(uint64_t offset, size_t bytes, vfs::SyncIntent intent) {
    if (!domain->writer)
        return 0;
    if (offset > domain->length() || bytes > domain->length() - offset)
        return -TU_EINVAL;
    // A previously poisoned medium stays failed even when this inode has no
    // dirty pages or physical ranges left to visit (notably mapped sync).
    if (auto error = __atomic_load_n(&domain->backing()->failure, __ATOMIC_ACQUIRE))
        return error;
    // Full/data-only both include packed inode records: size, block pointers,
    // permission stripping and timestamps share storage. Extra metadata is legal.
    (void)intent;
    if (domain->metadata_dependencies &&
        (domain->full_sync_required || sync_ranges.needs_full_sync())) {
        const auto error = domain->sync();
        if (error && error != -TU_EAGAIN)
            domain->writer->poison(error);
        return error;
    }
    if (domain->metadata_dependencies) {
        if (auto error = user::revoke_file(*this, 0, UINT64_MAX, user::FileRevoke::write_protect))
            return error;
        auto error = cache::writeback(cache, cache::maximum_capacity, 0, true).error;
        for (auto* range = sync_ranges.first(); range && !error; range = sync_ranges.next(*range)) {
            error = cache::writeback(*domain->backing(), cache::maximum_capacity, domain->epoch(),
                                     false, range->first, range->count)
                        .error;
        }
        if (!error && bytes) {
            const auto absolute = domain->base() + offset;
            error =
                cache::writeback(*domain->backing(), cache::maximum_capacity, domain->epoch(),
                                 false, absolute / 4096, (absolute % 4096 + bytes + 4095) / 4096)
                    .error;
        }
        // Always fence: completed/reclaimed pages no longer appear dirty.
        if (!error)
            error = cache::fence(*domain->backing(), domain->epoch());
        if (!error)
            sync_ranges.clear();
        else if (error != -TU_EAGAIN)
            domain->writer->poison(error);
        return error;
    }
    if (auto error = user::revoke_file(*this, 0, UINT64_MAX, user::FileRevoke::write_protect))
        return error;
    cache::Dependency dependencies[2] = {{&cache, 0, UINT64_MAX / 4096 + 1, 0, true},
                                         {domain->backing(), 0, 0, domain->epoch(), false}};
    if (bytes) {
        const auto absolute = domain->base() + offset;
        dependencies[1].first = absolute / 4096;
        dependencies[1].count = (absolute % 4096 + bytes + 4095) / 4096;
    }
    const auto error = cache::complete(dependencies, bytes ? 2 : 1);
    if (error && error != -TU_EAGAIN)
        domain->writer->poison(error);
    return error;
}

void Source::destroy(bool abandon_unlinked_data) {
    if (!domain)
        return;
    domain->lock();
    closed = true;
    if (domain->metadata_dependencies && (sync_ranges.count() || sync_ranges.needs_full_sync()))
        domain->full_sync_required = true; // A future reopen cannot lose its dependency proof.
    if (cache.mappings.count())
        debug::panic("file-cache", "live mappings at final retirement");
    dead = abandon_unlinked_data;
    if (cache.mappings.count() || discard() || cache::invalidate(cache, 0, UINT64_MAX / 4096 + 1))
        debug::panic("file-cache", "uncertain inode retirement");
    forget_writable(*this);
    *previous_link = next;
    if (next)
        next->previous_link = previous_link;
    previous_link = nullptr;
    next = nullptr;
    domain->unlock();
    // A background candidate can retain the object before trying the domain.
    // Closing admission and removing all indexed pages prevents new candidates.
    while (__atomic_load_n(&cache.references, __ATOMIC_ACQUIRE) != 1)
        thread::yield();
    sync_ranges.clear();
    if (read_ahead) {
        read_ahead->~ReadAhead();
        memory::deallocate(read_ahead);
        read_ahead = nullptr;
    }
    if (write_behind) {
        write_behind->~WriteBehind();
        memory::deallocate(write_behind);
        write_behind = nullptr;
    }
    domain = nullptr;
}
}
