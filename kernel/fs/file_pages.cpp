// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/storage_profile.hpp>
#include <kernel/tuning.hpp>
#include <kernel/clock.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/buffered_io.hpp>
#include <kernel/partition_media.hpp>
#include <kernel/block_cache.hpp>
#include <kernel/partition_view.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs.hpp>
#include <kernel/heap.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/folio.hpp>
#include <kernel/memory.hpp>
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

    uint64_t index_key() const {
        return ownership.page;
    }
};

struct Resident {
    Source* source;
    uint64_t page;
    LayoutView layout{};
    // Full, sparse and partial single-extent pages need no side allocation.
    // Multiple slices are private copies, never aliases into writer scratch.
    Layout::Extent single{};
    Resident* next = nullptr;
    Resident* previous = nullptr;
    bool indexed = false;

    uint64_t index_key() const {
        return page;
    }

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
    bool captured = false; ///< Transaction snapshot valid until the next mutation or writable PTE.
    unsigned preparations = 0; ///< Domain-exclusive reservations prevent eviction/revocation.
};

/**
 * Domain-local descriptor slabs. Like a typed Linux slab cache, only partial
 * slabs need links. The exclusive file domain already serializes their use,
 * so an indexed heap lookup and heap-pool lock for each page would be redundant.
 * Descriptor addresses stay stable until their last alias and index entry retire.
 */
struct ResidentSlab {
    struct Header {
        ResidentSlab* previous;
        ResidentSlab* next;
        Domain* owner;
        uint64_t free;
    } header;

    static constexpr unsigned slots = (memory::page_size - sizeof(Header)) / sizeof(Resident);
    static_assert(slots && slots < 64);
    static constexpr uint64_t all = (uint64_t(1) << slots) - 1;
    alignas(Resident) unsigned char storage[slots][sizeof(Resident)];

    void link(Domain& d) {
        header.previous = nullptr;
        header.next = d.partial;
        if (d.partial)
            d.partial->header.previous = this;
        d.partial = this;
    }

    void unlink(Domain& d) {
        if (header.previous)
            header.previous->header.next = header.next;
        else
            d.partial = header.next;
        if (header.next)
            header.next->header.previous = header.previous;
    }

    static Resident* create(Source& s, uint64_t page, const Layout& layout) {
        static_assert(sizeof(ResidentSlab) <= memory::page_size);
        auto& d = *s.domain;
        auto* slab = d.partial;
        if (!slab) {
            const auto frame = memory::allocate_frame();
            if (!frame)
                return nullptr;
            slab = new (reinterpret_cast<void*>(memory::direct_base + frame)) ResidentSlab;
            slab->header.owner = &d;
            slab->header.free = all;
            slab->link(d);
        }
        auto& free = slab->header.free;
        const auto slot = unsigned(__builtin_ctzll(free));
        free &= free - 1;
        if (!free)
            slab->unlink(d);
        auto* r = new (slab->storage[slot]) Resident{&s, page};
        if (layout.count == 1) {
            r->single = layout.extents[0];
            r->layout = {&r->single, 1};
        } else if (layout.count) {
            auto* extra = static_cast<Layout::Extent*>(
                memory::allocate(layout.count * sizeof(Layout::Extent)));
            if (!extra) {
                destroy(d, *r);
                return nullptr;
            }
            for (unsigned i = 0; i < layout.count; ++i)
                new (extra + i) Layout::Extent(layout.extents[i]);
            r->layout = {extra, layout.count};
        }
        return r;
    }

    static void destroy(Domain& d, Resident& r) {
        const auto address = reinterpret_cast<uintptr_t>(&r);
        auto* slab = reinterpret_cast<ResidentSlab*>(address & ~(memory::page_size - 1));
        const auto delta = address - reinterpret_cast<uintptr_t>(&slab->storage);
        const auto slot = delta / sizeof(Resident);
        auto& free = slab->header.free;
        if (slab->header.owner != &d || slot >= slots || delta % sizeof(Resident) ||
            (free & (uint64_t(1) << slot)))
            debug::panic("file-cache", "invalid resident release");
        if (r.layout.count > 1)
            memory::deallocate(const_cast<Layout::Extent*>(r.layout.extents));
        memory::deallocate(r.extra_aliases);
        r.~Resident();
        if (!free)
            slab->link(d);
        free |= uint64_t(1) << slot;
        if (free == all) {
            slab->unlink(d);
            slab->~ResidentSlab();
            memory::release_frame(reinterpret_cast<uintptr_t>(slab) - memory::direct_base);
        }
    }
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

// The driver sees immutable, checked slices. Keep ownership separate from
// the window so quarantining a ticket never pins the Source or its mount.
struct WriteImage final : block::WriteSnapshot {
    memory::ScratchAllocation allocation;

    explicit WriteImage(memory::ScratchAllocation storage)
        : block::WriteSnapshot(storage.base, storage.count * cache::page_size,
                               [](block::WriteSnapshot* p) {
                                   auto* image = static_cast<WriteImage*>(p);
                                   if (!memory::release_scratch(image->allocation))
                                       debug::panic("file-cache", "lost write image");
                                   image->~WriteImage();
                                   memory::deallocate(image);
                               }),
          allocation(storage) {}

    static WriteImage* prepare(unsigned pages) {
        auto* p = memory::allocate(sizeof(WriteImage), alignof(WriteImage));
        if (!p)
            return nullptr;
        const auto storage = memory::acquire_scratch(pages);
        if (!storage.base) {
            memory::deallocate(p);
            return nullptr;
        }
        return new (p) WriteImage(storage);
    }
};

/** Layout-pinned write snapshots outlive the preparing syscall. Data remains
 * dirty until completion validates its version; no second flight may snapshot
 * the same entry meanwhile. Retirement drains before releasing physical blocks. */
struct WriteFlight {
    cache::WritebackBatch pages;
    cache::DeviceWrite device;
    WriteImage* snapshot = nullptr;
    block::WriteSpan spans[block::read_span_limit];
    Resident* residents[cache::write_io_pages]{};
    WriteFlight* next = nullptr;
    // Taken for an idle flight while holding the domain. Submitters release
    // this mutex without reacquiring the domain, so a collector can join
    // a pending submit under domain exclusion without a lock cycle.
    thread::Mutex delivery;
    bool active = false;
    long error = 0; ///< Admission failure before a device ticket exists.
    unsigned span_count = 0;
};

struct WriteBehind {
    WriteFlight windows[2];
    unsigned active = 0;
};

WriteDispatch::~WriteDispatch() {
    if (first_)
        debug::panic("file-cache", "undelivered writeback");
}

void WriteDispatch::submit() {
    while (first_) {
        auto& w = *first_;
        storage_profile::Scope profile(storage_profile::Phase::file_submit,
                                       w.pages.count() * cache::page_size);
        first_ = w.next;
        w.next = nullptr;
        auto& d = *w.residents[0]->source->domain;
        w.error = w.pages.capture(w.snapshot->allocation.base);
        if (!w.error) {
            for (unsigned i = 0; i < w.pages.count(); ++i) {
                const auto valid = w.residents[i]->valid;
                if (valid < cache::page_size)
                    __builtin_memset(static_cast<uint8_t*>(w.snapshot->allocation.base) +
                                         i * cache::page_size + valid,
                                     0, cache::page_size - valid);
            }
            if (w.span_count) {
                // Keep contiguous I/O merged. Its first pinned page pays for
                // dispatch, even when a writeback helper submits the window.
                user::workload::IoScope scope(w.pages.payer(0));
                auto error = w.device.start(*d.backing(), w.spans, w.span_count,
                                            unsigned(tuning::get(tuning::write_inflight)),
                                            d.epoch(), *w.snapshot);
                // Partial admission owns tickets. Their final status comes
                // from advance(), even when a later range failed submission.
                if (error && !w.device.active())
                    w.error = error;
            }
        }
        w.delivery.unlock(); // No reference to this flight survives delivery.
    }
    last_ = nullptr;
}

namespace {
void warm_run(Source&, uint64_t first, unsigned maximum);

using LogicalIndex = cache::PageIndex<Resident>;
using PhysicalIndex = cache::PageIndex<Domain::Alias>;

// Reserve the logical key while the domain excludes other readers. All failure
// paths release the reservation with the unpublished resident. Relayout keeps
// the old key until an infallible in-place swap after byte publication.
Resident* prepare_resident(Source& s, uint64_t page, const Layout& layout) {
    auto* r = ResidentSlab::create(s, page, layout);
    if (!r)
        return nullptr;
    LogicalIndex::Changes changes;
    auto result = s.page_index.insert(*r, changes);
    if (result == LogicalIndex::Result::need_branch) {
        if (!changes.prepare()) {
            ResidentSlab::destroy(*s.domain, *r);
            return nullptr;
        }
        result = s.page_index.insert(*r, changes);
    }
    if (result != LogicalIndex::Result::inserted)
        debug::panic("file-cache", "duplicate canonical page");
    r->indexed = true;
    return r;
}

void release_resident(Domain& d, Resident& r) {
    LogicalIndex::Changes retired;
    if (r.indexed && !r.source->page_index.replace(r, nullptr, retired))
        debug::panic("file-cache", "missing canonical page");
    ResidentSlab::destroy(d, r);
}

unsigned residency_limit() {
    const auto requested = unsigned(tuning::get(tuning::file_pages));
    const auto available = cache::data_budget();
    return requested && requested < available ? requested : available;
}

Domain::Alias* first_alias(Domain& d, uint64_t page) {
    return d.alias_index.find(page);
}

Domain::Alias* alias(Domain& domain, uint64_t sector) {
    for (auto* a = first_alias(domain, sector / 8); a; a = a->next)
        if ((a->ownership.mask & (1u << (sector % 8))) &&
            __atomic_load_n(&a->resident->active, __ATOMIC_ACQUIRE))
            return a;
    return nullptr;
}

Resident* find(Source& source, uint64_t page) {
    return source.page_index.find(page);
}

void detach_locked(Resident&, PhysicalIndex::Changes&);

// New private residents only. Install all claims under one physical-writeback
// and alias admission; an overlap rolls back the installed prefix before return.
long attach_many(Resident* const* residents, unsigned count, Resident* const* replacing = nullptr) {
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

    // Domain and physical writeback ownership span branch allocation. Readers
    // of the IRQ-safe index see only established claims. Never call the heap
    // while the alias spinlock is held, including during rollback.
    PhysicalIndex::Changes changes;
    unsigned i = 0;
    long error = 0;
    while (i < count) {
        {
            LockedIrq lock(d.alias_lock);
            while (i < count) {
                auto& resident = *residents[i];
                if (resident.aliases_used == sizes[i]) {
                    ++i;
                    continue;
                }
                auto& entry = resident.alias_at(resident.aliases_used);
                auto* head = first_alias(d, entry.ownership.page);
                for (auto* a = head; a; a = a->next)
                    if ((a->ownership.mask & entry.ownership.mask) &&
                        (!replacing || a->resident != replacing[i])) {
                        error = -TU_EIO;
                        break;
                    }
                if (error)
                    break;
                if (head) {
                    entry.next = head->next;
                    head->next = &entry;
                } else {
                    const auto result = d.alias_index.insert(entry, changes);
                    if (result == PhysicalIndex::Result::need_branch)
                        break;
                    if (result != PhysicalIndex::Result::inserted)
                        debug::panic("file-cache", "duplicate physical key");
                }
                ++resident.aliases_used;
            }
        }
        if (i == count)
            return 0;
        if (!error && changes.prepare())
            continue;
        LockedIrq lock(d.alias_lock);
        for (unsigned undo = 0; undo <= i; ++undo) {
            detach_locked(*residents[undo], changes);
            residents[undo]->aliases_used = 0;
        }
        return error ? error : -TU_ENOMEM;
    }
    return 0;
}

// Physical writeback and alias_lock are held across the complete batch.
void detach_locked(Resident& resident, PhysicalIndex::Changes& retired) {
    auto& d = *resident.source->domain;
    for (unsigned i = 0; i < resident.aliases_used; ++i) {
        auto& a = resident.alias_at(i);
        auto* head = first_alias(d, a.ownership.page);
        if (!head)
            debug::panic("file-cache", "lost physical key");
        if (head == &a) {
            if (!d.alias_index.replace(a, a.next, retired))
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
    PhysicalIndex::Changes retired;
    {
        LockedIrq lock(d.alias_lock);
        for (unsigned i = 0; i < count; ++i)
            detach_locked(*residents[i], retired);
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
    // Retire fully covered clean shadows at publication. Pinned or dirty
    // shadows remain masked until retire_physical_shadows drains them.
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
    if (!count || count > cache::io_pages || uint64_t(d.pages) + count > residency_limit())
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
        residents[i] = prepare_resident(s, first + i, d.layouts[i]);
        if (!residents[i]) {
            error = -TU_ENOMEM;
            break;
        }
        const auto remaining = s.size - (first + i) * 4096;
        residents[i]->valid = remaining < 4096 ? unsigned(remaining) : 4096;
        auto* out = static_cast<uint8_t*>(output[i]);
        if (tuning::get(tuning::read_zero_full))
            __builtin_memset(out, 0, cache::page_size);
        else
            d.layouts[i].clear_holes(out);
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
        error = cache::device_read_ranges(
            *d.backing(), d.reads, spans, demand ? 1 : unsigned(tuning::get(tuning::read_inflight)),
            d.epoch(), demand ? cache::ReadAdmission::progress : cache::ReadAdmission::bulk);
    if (!error) {
        for (unsigned i = 0; i < count; ++i) {
            const auto tail = s.size - (first + i) * 4096;
            if (tail < cache::page_size)
                __builtin_memset(static_cast<uint8_t*>(output[i]) + tail, 0,
                                 cache::page_size - tail);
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

// A log credit reservation may synchronously commit an older transaction
// and drain ordinary file pages. Never give the log spans into the shared
// home-write scratch. Borrow the pinned input directly and pass the valid
// prefix so the log can zero the EOF suffix in its own snapshot.
long stage_log(Source& s, const Resident& r, const void* input) {
    if (r.captured)
        return 0;
    auto& d = *s.domain;
    auto* bytes = static_cast<const uint8_t*>(input);
    for (unsigned i = 0; i < r.layout.count; ++i) {
        const auto& e = r.layout.extents[i];
        const auto available = r.valid > e.offset ? r.valid - e.offset : 0;
        if (auto error = d.stage_data(d.transaction, e.disk, bytes + e.offset, e.bytes,
                                      available < e.bytes ? available : e.bytes))
            return error;
    }
    return 0;
}

// The group-sync path can supply a prefilled snapshot. Always clear the
// bytes past EOF before a final sector is submitted, including on scratch reuse.
void stage_page(uint8_t* snapshot, const void* input, unsigned valid) {
    if (input && valid)
        x86::copy_ram(snapshot, input, valid);
    if (valid < cache::page_size)
        __builtin_memset(snapshot + valid, 0, cache::page_size - valid);
}

long write_page(void* context, uint64_t page, const void* input) {
    auto& s = *static_cast<Source*>(context);
    auto& d = *s.domain;
    auto* r = find(s, page);
    if (!r || !r->active || r->valid > cache::page_size || !input)
        return -TU_EIO;
    if (s.logs_data()) {
        if (auto e = stage_log(s, *r, input))
            return e;
        return d.commit_data(d.transaction);
    }
    stage_page(d.staging, input, r->valid);
    for (unsigned i = 0; i < r->layout.count; ++i) {
        const auto& e = r->layout.extents[i];
        if (auto error = d.raw_write(e.disk, d.staging + e.offset, e.bytes))
            return error;
    }
    return 0;
}

// Translate independently validated file slices. Adjacent logical offsets
// do not imply physically contiguous, exclusively owned sectors. Group sync
// has already copied the bytes into the domain staging area.
long plan_page(Source& s, uint64_t page, unsigned slot, unsigned& spans, const void* input) {
    auto& d = *s.domain;
    const auto* r = find(s, page);
    if (!r || !r->active || r->valid > cache::page_size)
        return -TU_EIO;
    auto* snapshot = d.write_batch + slot * cache::page_size;
    stage_page(snapshot, input, r->valid);
    for (unsigned j = 0; j < r->layout.count; ++j) {
        const auto& e = r->layout.extents[j];
        if (e.disk > d.length() || e.bytes > d.length() - e.disk || spans >= block::read_span_limit)
            return -TU_EIO;
        d.writes[spans++] = {d.base() + e.disk, snapshot + e.offset, e.bytes};
    }
    return 0;
}

long submit_pages(Domain& d, unsigned spans, bool final_data = false) {
    const auto error =
        spans ? cache::device_write_ranges(*d.backing(), d.writes, spans,
                                           unsigned(tuning::get(tuning::write_inflight)), d.epoch(),
                                           final_data)
              : 0;
    if (error && error != -TU_EAGAIN)
        d.writer->poison(error);
    return error;
}

// Cache holds ordered content leases and domain admission through completion.
long write_pages(void* context, cache::WriteVector input) {
    auto& s = *static_cast<Source*>(context);
    if (!input.count || input.count > cache::write_io_pages)
        return -TU_EINVAL;
    if (s.logs_data()) {
        for (unsigned i = 0; i < input.count; ++i) {
            const auto* r = find(s, input.page(i));
            if (!r || !r->active || r->valid > cache::page_size)
                return -TU_EIO;
            if (auto e = stage_log(s, *r, input.data(i)))
                return e;
        }
        return s.domain->commit_data(s.domain->transaction);
    }
    unsigned spans = 0;
    for (unsigned i = 0; i < input.count; ++i)
        if (auto e = plan_page(s, input.page(i), i, spans, input.data(i)))
            return e;
    return submit_pages(*s.domain, spans);
}

// Multiple small files in one fence can occupy the device queues together.
// Never combine a journal-data callback with ordinary home writes.
long write_group(Domain& d) {
    auto& batch = d.tail_batch;
    auto error = batch.capture(d.write_batch);
    unsigned spans = 0;
    for (unsigned i = 0; !error && i < batch.count(); ++i) {
        auto& s = *static_cast<Source*>(batch.owner(i).context);
        error = s.domain != &d ? -TU_EIO : plan_page(s, batch.page(i), i, spans, nullptr);
    }
    if (!error) {
        user::workload::IoScope scope(batch.payer(0));
        error = submit_pages(d, spans, true);
    }
    const auto claimed = batch.count();
    const auto cleaned = batch.finish(error);
    return error ? error : cleaned == claimed ? 0 : -TU_EIO;
}

void unlink_resident(Resident& r, bool detached = false) {
    auto& s = *r.source;
    auto& d = *s.domain;
    if (!detached)
        detach(r);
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
    PhysicalIndex::Changes retired;
    {
        LockedIrq lock(d.alias_lock);
        detach_locked(old, retired);
        __atomic_store_n(&replacement.active, true, __ATOMIC_RELEASE);
    }
    LogicalIndex::Changes change;
    if (!s.page_index.replace(old, &replacement, change))
        debug::panic("file-cache", "lost relayout page index");
    old.indexed = false;
    replacement.indexed = true;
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
                error =
                    cache::invalidate(*d.backing(), r.first, pages, d.epoch(), false, false, true);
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
            if (auto error = s.protect_writes(first, window))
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
    if (source || used || append)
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
        if (!(wait ? w.delivery.lock() : w.delivery.try_lock())) {
            if (wait)
                debug::panic("file-cache", "cannot join writeback submission");
            continue;
        }
        // Reuse needs domain exclusion, held by this collector.
        w.delivery.unlock();
        auto result = w.error;
        if (!result) {
            user::workload::IoScope scope(w.pages.payer(0));
            result = w.device.advance(wait);
        }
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
        w.snapshot->put();
        w.snapshot = nullptr;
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

long Source::drain_dense() {
    // Page-ordered sync can reuse streaming I/O even if the application
    // dirtied memory via mmap or random writes. The domain prevents new
    // writes; only successful version-matched completions count as progress.
    uint64_t cursor;
    if (logs_data() || writable_link || !cache::WritebackBatch::dense_window(cache, cursor))
        return 0;
    while (cache.dirty_pages >= cache::write_io_pages) {
        const auto before = cache.dirty_pages;
        schedule_writes(nullptr, &cursor);
        if (auto e = collect_writes(true))
            return e;
        if (cache.dirty_pages >= before)
            break; // Pressure or a gap: the ordinary drain covers the rest.
    }
    return 0;
}

void Source::schedule_writes(WriteDispatch* deferred, uint64_t* cursor) {
    storage_profile::Scope profile(storage_profile::Phase::file_write_prepare);
    const auto windows = unsigned(tuning::get(tuning::write_ahead_windows));
    if (!domain->writer || logs_data() || closed || relayout_pending || collect_writes(false) ||
        !windows || __atomic_load_n(&cache.failure, __ATOMIC_ACQUIRE))
        return;
    constexpr auto count = cache::write_io_pages;
    const auto limit = residency_limit();
    // Pipeline sequential transfers. Scattered writers benefit from waiting
    // for adjacent dirty pages until pressure, age or explicit sync selects
    // them. Already submitted writes were collected above in either case.
    if (count > limit / 2 || __atomic_load_n(&cache.dirty_pages, __ATOMIC_ACQUIRE) < count ||
        (!cursor && __atomic_load_n(&cache.dirty_run, __ATOMIC_RELAXED) < count))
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
        if ((!cursor && protect_writes()) || !cache::track_io(cache))
            break;
        w.snapshot = WriteImage::prepare(count);
        if (!w.snapshot)
            break;
        if (w.pages.claim(cache, count, cursor)) {
            w.snapshot->put();
            w.snapshot = nullptr;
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
            auto* data = static_cast<uint8_t*>(w.snapshot->allocation.base) + i * 4096;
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
            w.snapshot->put();
            w.snapshot = nullptr;
            d.writer->poison(error);
            break;
        }
        if (!w.delivery.try_lock())
            debug::panic("file-cache", "idle flight still submitting");
        w.span_count = spans;
        w.active = true;
        ++pipeline.active;
        d.pending_writes += w.pages.count();
        WriteDispatch immediate;
        auto& dispatch = deferred ? *deferred : immediate;
        if (dispatch.last_)
            dispatch.last_->next = &w;
        else
            dispatch.first_ = &w;
        dispatch.last_ = &w;
        if (!deferred) {
            immediate.submit();
            if (w.error || !spans)
                (void)collect_writes(true);
            if (w.error)
                break;
        }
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
        long error;
        {
            user::workload::IoScope scope(w.pages.payer());
            error = w.device.advance(wait, w.cancelled);
        }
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

// Both asynchronous and queued reads reserve clean headroom under the
// caller's domain lease. The estimate can race other domains. Never chase
// stolen frames, write dirty data or age a whole filesystem for speculation.
static bool prepare_prediction(void* context, unsigned count) {
    auto& d = *static_cast<Source*>(context)->domain;
    auto limit = residency_limit();
    if (!count || count > limit || d.pages > limit ||
        (d.writer && __atomic_load_n(&d.backing()->dirty_pages, __ATOMIC_ACQUIRE)))
        return false;
    if (d.pages <= limit - count && cache::can_back_data(count))
        return true;

    cache::grow_for_demand();
    limit = residency_limit();
    if (count > limit || d.pages > limit)
        return false;
    const auto initial = d.pages;
    while (d.pages > limit - count || !cache::can_back_data(count)) {
        const auto retired = initial - d.pages;
        if (retired >= count || d.trim_one(count - retired))
            return false;
    }
    return true;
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
        if (!prepare_prediction(this, count))
            return true;
        if (map_range(at, count, d.layouts) || !cache::track_io(cache))
            break;
        unsigned made = 0;
        for (; made < count; ++made) {
            auto* r = prepare_resident(*this, at + made, d.layouts[made]);
            if (!r)
                break;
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
            if (tuning::get(tuning::read_zero_full))
                __builtin_memset(output, 0, cache::page_size);
            else
                r->layout.clear_holes(output);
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
        if (valid && spans) {
            user::workload::IoScope scope(w.pages.payer());
            valid = !w.device.start(*d.backing(), w.spans, spans,
                                    unsigned(tuning::get(tuning::read_inflight)), d.epoch());
        }
        if (!valid) {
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

void WriteBatch::prefill_append(Source& s, uint64_t offset, const uint8_t* data, size_t bytes) {
    const auto count = bytes / cache::page_size;
    if (source || append || !data || s.size != offset || offset % cache::page_size ||
        bytes % cache::page_size || !count || count > capacity ||
        count > tuning::get(tuning::page_batch_pages))
        return;

    // Neither a fault nor a read-ahead request can name these pages while
    // the inode writer holds EOF stable. Only the cache sees the empty keys.
    storage_profile::Scope profile(storage_profile::Phase::file_prefill, bytes);
    append = &s;
    first_append = offset / cache::page_size;
    prepaid = count;
    uint64_t indices[capacity];
    cache::ReplacementPin* pins[capacity];
    for (unsigned i = 0; i < count; ++i) {
        indices[i] = first_append + i;
        pins[i] = &pages[i].pin;
    }
    if (cache::prepare_replacements(s.cache, indices, pins, count, data))
        cancel_append();
}

void WriteBatch::cancel_append() {
    if (!append)
        return;
    // A failed prepare can have adopted only a prefix. Its normal finish
    // retires that prefix under domain admission. No alias exists for the rest.
    if (used < prepaid) {
        cache::ReplacementPin* pins[capacity];
        for (unsigned i = used; i < prepaid; ++i)
            pins[i - used] = &pages[i].pin;
        cache::release_replacements(pins, prepaid - used);
        const auto error = cache::invalidate(append->cache, first_append + used, prepaid - used, 0,
                                             false, false, true);
        if (error && !__atomic_load_n(&append->cache.failure, __ATOMIC_ACQUIRE))
            debug::panic("file-cache", "unpublished append retirement");
    }
    prepaid = 0;
    append = nullptr;
}

long WriteBatch::prepare(Source& s, const WritePage* replacement, unsigned count) {
    storage_profile::Scope profile(storage_profile::Phase::file_reserve, count * 4096);
    if (source || !replacement || !count || count > capacity || !s.domain->writer)
        return -TU_EINVAL;
    if (append) {
        bool matches = append == &s && prepaid == count;
        for (unsigned i = 0; i < count && matches; ++i)
            matches = replacement[i].page == first_append + i;
        if (!matches)
            cancel_append();
    }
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
            r = prepare_resident(s, in.page, in.layout);
            if (!r)
                return -TU_ENOMEM;
            r->active = false;
            // Domain-private until all ownership claims have been admitted.
            publish_resident(*r);
        } else if (!r->active)
            return -TU_EIO;
        auto& page = pages[used++];
        page.resident = r;
        page.created = created;
        ++r->preparations;
        if (!created && !r->layout.same_storage(in.layout.view())) {
            const bool releases_storage = !in.layout.view().preserves_storage(r->layout);
            if (releases_storage &&
                (in.valid >= r->valid || !in.layout.view().preserves_storage(r->layout, in.valid)))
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
            page.replacement = ResidentSlab::create(s, in.page, in.layout);
            if (!page.replacement)
                return -TU_ENOMEM;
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
    if (append)
        return 0;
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
        data[i] = input[i].bytes();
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
        // The owner holds the write gate from canonical publication until
        // its prepaid journal images are installed. Hardware-writable mappings
        // must take a new write fault before they can invalidate that proof.
        pages[i].resident->captured =
            source->logs_data() && input[i].captured && !source->cache.mappings.count();
        // Backing publication excludes physical writeback while masks change.
        __atomic_store_n(&pages[i].resident->active, true, __ATOMIC_RELEASE);
    }
    return 0;
}

void WriteBatch::finish(WriteDispatch* deferred) {
    if (!source)
        return;
    auto& d = *source->domain;
    cache::ReplacementPin* pins[capacity];
    for (unsigned i = 0; i < used; ++i)
        pins[i] = &pages[i].pin;
    cache::release_replacements(pins, used);
    cancel_append();

    // A write may supersede physical-cache entries. Drop complete clean
    // shadows in runs, preserving any dirty or pinned range for normal
    // masked writeback. Final alias retirement requires a successful drain.
    uint64_t first = 0;
    unsigned run = 0;
    auto retire = [&] {
        if (run)
            (void)cache::invalidate(*d.backing(), first, run, d.epoch(), false);
        run = 0;
    };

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
            for (unsigned j = 0; j < r->aliases_used; ++j) {
                const auto& ownership = r->alias_at(j).ownership;
                const auto p = ownership.page;
                if (ownership.mask != 255 && d.owned_mask(p) != 255)
                    continue;
                if (run && (p != first + run || run == cache::io_pages))
                    retire();
                if (!run)
                    first = p;
                ++run;
            }
        }
        page.resident = nullptr;
        page.created = false;
    }
    retire();
    if (layout_change)
        source->relayout_pending = false;
    source->schedule_writes(deferred);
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
    storage_profile::Scope wait(storage_profile::Phase::file_domain_wait);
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
    if (partial || sources || writable_sources || dirty_sources.first || logged_sources.first ||
        resident || oldest || !alias_index.empty())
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

// Shared write faults and snapshots both hold the exclusive domain. A fork
// can inherit writable PTEs only within its parent's enrolled window.
static void forget_writable(Source& s) {
    if (s.writable_link) {
        *s.writable_link = s.writable_next;
        if (s.writable_next)
            s.writable_next->writable_link = s.writable_link;
        s.writable_link = nullptr;
        s.writable_next = nullptr;
    }
}

long Source::protect_writes(uint64_t first, uint64_t count) {
    if (!writable_link || first >= writable_end)
        return 0;
    // Clamp before addition. Protect every alias of the intersection, including
    // inherited mappings, and wait for shootdown before retiring either edge.
    const auto end = count >= writable_end - first ? writable_end : first + count;
    if (first < writable_first)
        first = writable_first;
    if (first >= end)
        return 0;
    if (auto error = user::revoke_file(*this, first, end - first, user::FileRevoke::write_protect))
        return error;
    if (first == writable_first) {
        if (end == writable_end)
            forget_writable(*this);
        else
            writable_first = end;
    } else if (end == writable_end) {
        writable_end = first;
    }
    // A hole in the middle is harmless. Keep a single bounding interval so
    // admission during a write fault can never need a metadata allocation.
    return 0;
}

long Domain::revoke_writers() {
    while (auto* s = writable_sources)
        if (auto error = s->protect_writes())
            return error;
    return 0;
}

long Domain::sync() {
    // Flush transaction sources first. A batch can itself seal a full
    // journal commit, which calls sync_home() while its input is locked.
    if (logged_sources.first) {
        if (auto error = revoke_writers())
            return error;
        while (auto* object = cache::next_dirty(logged_sources)) {
            const auto before = object->dirty_pages;
            if (auto error = cache::writeback(*object, cache::maximum_capacity, 0, true).error)
                return error;
            if (object->dirty_pages >= before)
                return -TU_EIO;
        }
    }
    return sync_home();
}

long Domain::stage_metadata(uint64_t offset, const void* data, size_t bytes) {
    if (!writer || !data || !bytes || offset > length() || bytes > length() - offset ||
        ((base() + offset) | bytes) % 512)
        return -TU_EINVAL;
    auto& media = *backing();
    auto at = base() + offset;
    auto* input = static_cast<const uint8_t*>(data);
    while (bytes) {
        const auto within = unsigned(at % cache::page_size);
        const auto room = cache::page_size - within;
        const auto n = bytes < room ? bytes : room;
        const auto mask = ((1u << (n / 512)) - 1) << (within / 512);
        if (owned_mask(at / cache::page_size) & mask)
            return -TU_EIO;

        // Like JBD2 checkpoint batches, submit earlier buffers as we run
        // out of room. A whole transaction need not fit beside resident
        // file data. A single-page cache store can refuse admission only
        // *before* copying any of this slice. Never retry a submitted I/O.
        auto error = cache::store(media, at, input, n, epoch());
        if (error == -TU_EAGAIN) {
            const auto progress = cache::writeback(media, cache::write_io_pages, epoch());
            if (progress.error)
                return progress.error;
            // Another worker can finish the writeback before we start.
            // Recheck once even if we submitted nothing ourselves.
            error = cache::store(media, at, input, n, epoch());
        }
        if (error)
            return error;
        bytes -= n;
        input += n;
        at += n;
    }
    return 0;
}

long Domain::sync_home() {
    // Cancel speculation before quiescing storage. In the common case
    // there is no read window and no reason to walk the inode cache.
    if (pending_reads)
        for (auto* s = sources; s && pending_reads; s = s->next)
            s->collect_reads(UINT64_MAX, true);
    if (auto error = revoke_writers())
        return error;

    // The domain gate excludes new publishers. Pending snapshots remain
    // dirty until writeback drains them and matches their original versions.
    // Use a single backing fence for the journal or dependency transaction.
    const bool batch = metadata_dependencies || sync_transaction;
    bool multiple;
    while (auto* object = cache::next_dirty(dirty_sources, &multiple)) {
        // A single dirty page at an explicit journal fence can go
        // straight to stable storage. A pending snapshot still belongs to
        // its flight and must go through the ordinary collection path.
        const bool single = sync_transaction && !multiple && object->dirty_pages == 1 &&
                            !__atomic_load_n(&backing()->dirty_pages, __ATOMIC_ACQUIRE) &&
                            !tail_batch.claim(*object, 1);
        if (single || (batch && multiple && tail_batch.claim_group(dirty_sources))) {
            if (auto e = write_group(*this))
                return e;
            continue;
        }
        const auto before = object->dirty_pages;
        if (batch && before >= cache::write_io_pages)
            if (auto e = static_cast<Source*>(object->context)->drain_dense())
                return e;
        const auto error = batch ? cache::writeback(*object, cache::maximum_capacity, 0, true).error
                                 : cache::flush_held(*object);
        if (error)
            return error;
        if (object->dirty_pages >= before)
            return -TU_EIO;
    }
    long error = 0;
    if (writer) {
        if (batch) {
            error = cache::writeback(*backing(), cache::maximum_capacity, epoch()).error;
            if (!error)
                error = cache::fence(*backing(), epoch());
        } else {
            error = cache::flush(*backing(), epoch());
        }
    }
    if (!error && metadata_dependencies) {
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
        auto* object = cache::next_dirty(prefer_logged ? logged_sources : dirty_sources);
        if (!object)
            object = cache::next_dirty(prefer_logged ? dirty_sources : logged_sources);
        if (object) {
            prefer_logged = object->local_dirty != &logged_sources;
            prefer_physical = true;
            auto& file = *static_cast<Source*>(object->context);
            if (auto error = file.protect_writes())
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

long Domain::trim_one(unsigned prediction) {
    if (!prediction) {
        const auto before = cache::data_budget();
        cache::grow_for_demand();
        if (before < cache::data_budget() && pages < residency_limit())
            return 0;
    }
    // Cold pages yield first. Repeated hits earn a second aging pass; managed
    // PTE pins must be revoked before explicit cache invalidation. A bounded
    // third pass handles an entirely hot domain.
    auto limit = unsigned(tuning::get(tuning::page_batch_pages));
    if (prediction && prediction < limit)
        limit = prediction;
    for (unsigned pass = 0; pass < 3; ++pass) {
        auto scans = cache::io_pages;
        for (auto* candidate = oldest; candidate; candidate = candidate->domain_previous) {
            auto& source = *candidate->source;
            if (prediction) {
                if (!scans--)
                    break;
                if (source.cache.mappings.count() || candidate->preparations ||
                    __atomic_load_n(&source.cache.dirty_pages, __ATOMIC_ACQUIRE) ||
                    (source.write_behind && source.write_behind->active))
                    continue;
            }
            if (cache::cold(source.cache, candidate->page)) {
                Resident* batch[cache::io_pages]{candidate};
                unsigned count = 1;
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
        }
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
        // A redirected store can span several pages. Check ownership one
        // page at a time when it can invalidate a transaction snapshot.
        if (write && a && a->resident->source->logs_data()) {
            a->resident->captured = false;
            if (amount > 4096 - at % 4096)
                amount = 4096 - at % 4096;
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

void Source::set_data_log(bool enabled) {
    if (enabled == logs_data())
        return;
    if (cache.dirty_pages || pending_io() || writable_link || !domain->writer ||
        (enabled && (!domain->stage_data || !domain->commit_data)))
        debug::panic("file-cache", "data-log transition with live ownership");
    cache.local_dirty = enabled ? &domain->logged_sources : &domain->dirty_sources;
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
    cache.managed_slots = &d.indexed;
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
    cache.prepare_read_ahead = prepare_prediction;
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
    cache.write_vector = write_pages;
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
        const auto error = s.closed ? -TU_EAGAIN : s.protect_writes();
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
        s.domain->unlock();
        return ok;
    };
    previous_link = &d.sources;
    next = d.sources;
    if (next)
        next->previous_link = &this->next;
    d.sources = this;
}

long Source::warm_folio(uint64_t first, unsigned maximum) {
    constexpr auto order = memory::PageAllocator::span_order;
    constexpr size_t count = size_t(1) << order;
    if (!enter || pager || closed || (first & (count - 1)) || first + count > size / 4096 ||
        cache::resident(cache, first) || !cache::can_back_data(count) ||
        memory::pages.free_pages() <= tuning::get(tuning::cache_free_pages) + 2 * count)
        return warm_demand(first, maximum);
    memory::Folio run(order);
    if (!run)
        return warm_demand(first, maximum);
    // The file lease excludes layout changes, but every ordinary fill
    // revalidates its own keys. Stop at a hit or competing fill. The unused
    // suffix returns immediately, with no extra read after an I/O failure.
    while (run) {
        const auto before = run.size();
        const auto error = warm_demand(first + count - before, unsigned(before), nullptr, &run);
        // Errors past the demanded window belong to subsequent faults.
        // Never replay a failed demand read as a small speculative fill.
        if (error && before == count)
            return error;
        if (error || before == run.size())
            break;
    }
    if (run.size() != count) {
        memory::record(memory::Counter::cache_runs);
        memory::record(memory::Counter::cache_run_pages, count - run.size());
    }
    return 0;
}

long Source::warm_demand(uint64_t page, unsigned maximum, DemandOutput* output,
                         memory::Folio* run) {
    if (output)
        output->copied = 0;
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
    // A buffered read already owns a private transfer arena. It can be
    // the cold I/O destination while the cache publication is speculative.
    // Faults and unaligned reads still need a separate, whole-page buffer.
    const bool borrow = output && output->data && output->capacity >= count * cache::page_size;
    const auto temporary = borrow ? 0 : count;
    finish.scratch = memory::acquire_scratch(temporary + (sizeof(Plan) + 4095) / 4096);
    if (!finish.scratch.base)
        return -TU_EAGAIN; // Retry with the prepaid, domain-serialized fill storage.
    auto* scratch = static_cast<uint8_t*>(finish.scratch.base);
    auto* data = borrow ? output->data : scratch;
    auto& plan = *new (scratch + temporary * 4096) Plan{};

    d.lock();
    const auto generation = layout_ranges.generation();
    // Do not shorten a demand read to whatever space happens to be free.
    // The inode lease protects the plan across I/O. Reclaim only after
    // rechecking the missing prefix on return, when it can actually be used.
    unsigned missing = 0;
    while (missing < count && !find(*this, page + missing))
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
        error = cache::device_read_ranges(
            *d.backing(), plan.spans, spans, unsigned(tuning::get(tuning::read_inflight)),
            d.epoch(), cache::ReadAdmission::parallel, {data, count * cache::page_size});
        if (error)
            return error;
    }
    const auto valid = size - page * 4096;
    if (valid < count * 4096)
        __builtin_memset(data + valid, 0, count * 4096 - valid);

    d.lock();
    error = probe(); // Another path can publish during I/O.
    if (error == -TU_EAGAIN && generation == layout_ranges.generation()) {
        unsigned n = 0;
        while (n < count && !find(*this, page + n))
            ++n;
        count = n;
        cache::ReadBatch fill;
        // Make room for the whole demand window under the domain gate.
        // Another mount or the executable cache may also occupy slots.
        // Retry admission only after retiring a victim, never the device read.
        while (count) {
            if (uint64_t(d.pages) + count <= residency_limit()) {
                error = fill.prepare(cache, page, count, run);
                if (error != -TU_EAGAIN)
                    break;
            }
            if (auto e = d.trim_one()) {
                error = e == -TU_EBUSY ? -TU_EAGAIN : e;
                break;
            }
        }
        if (!error) {
            error = fill.lock() ? 0 : -TU_EAGAIN;
            unsigned prepared = 0;
            while (!error && prepared < count) {
                auto* r = prepare_resident(*this, page + prepared, plan.layouts[prepared]);
                if (!r) {
                    error = -TU_ENOMEM;
                    break;
                }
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
            if (!error && borrow)
                output->copied = count * cache::page_size;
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
    const bool complete = !(offset % cache::page_size) && !(bytes % cache::page_size);
    if (policy == WritePolicy::replace_in_place && (offset == size || complete) &&
        last - first <= cache::io_pages) {
        // The transactional mapper validates every changed block. Whole
        // replacements do not need the previous data, even for sparse files.
        // Retire old layout proofs before it claims holes or extends EOF.
        // A writeback on fixed sectors can finish by dirty version.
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
    while (uint64_t(domain.pages) + maximum > residency_limit())
        if (domain.trim_one())
            return;
    (void)cache::warm(source.cache, first, maximum);
}
}

long Source::read_resident(uint64_t offset, void* output, size_t bytes, bool fill_misses,
                           DirectRead* direct) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::file_copy, bytes);
    if (closed || offset > size || bytes > size - offset)
        return -TU_EINVAL;
    auto* out = static_cast<uint8_t*>(output);
    bool batch_hits = true;
    while (bytes) {
        const auto requested = (offset % 4096 + bytes + 4095) / 4096;
        if (batch_hits && (requested > 1 || direct)) {
            cache::ResidentBatch batch;
            const auto n = unsigned(requested < cache::io_pages ? requested : cache::io_pages);
            auto error = batch.acquire(cache, offset / 4096, n);
            if (!error) {
                const auto valid = n * cache::page_size - offset % 4096;
                const auto amount = bytes < valid ? bytes : valid;
                if (direct && amount == bytes) {
                    const auto e =
                        batch.transfer(direct->target, direct->position, offset % 4096, amount);
                    if (e != -TU_EAGAIN) {
                        direct->delivered = !e;
                        return e;
                    }
                }
                direct = nullptr;
                if (auto e = batch.read(offset % 4096, out, amount))
                    return e;
                offset += amount;
                out += amount;
                bytes -= amount;
                continue;
            }
            if (error != -TU_EAGAIN)
                return error;
            // A partial resident prefix must make progress before the first
            // missing page can be filled under a separate domain admission.
            // Do not re-probe a shrinking resident prefix on every page.
            batch_hits = false;
        }
        cache::Lease lease;
        auto error = cache::acquire_resident(cache, offset / 4096, lease);
        if (error == -TU_EAGAIN && fill_misses) {
            const auto count = unsigned((offset % 4096 + bytes + 4095) / 4096);
            DemandOutput window{out, bytes};
            error = warm_demand(offset / 4096, count, offset % 4096 ? nullptr : &window);
            if (!error && window.copied) {
                offset += window.copied;
                out += window.copied;
                bytes -= window.copied;
                continue;
            }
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
        cache::observe_read(cache, start, end, size / 4096 * 4096, 0, advice == TU_FADV_SEQUENTIAL);
    return 0;
}

void Source::remember_writable(uint64_t first, unsigned count) {
    // Offset validation and the fault window bound the sum to file pages.
    const auto end = first + count;
    if (writable_link) {
        if (first < writable_first)
            writable_first = first;
        if (end > writable_end)
            writable_end = end;
        return;
    }
    writable_first = first;
    writable_end = end;
    writable_next = domain->writable_sources;
    writable_link = &domain->writable_sources;
    if (writable_next)
        writable_next->writable_link = &writable_next;
    domain->writable_sources = this;
}

long Source::overwrite(uint64_t offset, size_t bytes, const void* data, cache::FramePin* pin,
                       unsigned pin_count, vfs::Transfer* transfer, size_t position) {
    // Probe at most one transfer window, including both unaligned edges.
    // All ranges and leases must be available before publishing the timestamp
    // or any bytes. A missing page, hole or unwritten slice takes the normal
    // filesystem transaction path for the whole window.
    constexpr auto page_bytes = cache::page_size;
    const auto window = pin ? cache::io_pages * page_bytes : vfs::ReadBuffer::capacity;
    if (!admit_overwrite || !domain->writer || relayout_pending || !bytes || bytes > window ||
        offset >= size || bytes > size - offset ||
        unsigned(data != nullptr) + (pin != nullptr) + (transfer != nullptr) != 1)
        return -TU_EAGAIN;
    const auto first = offset / page_bytes;
    const auto count = unsigned((offset + bytes - 1) / page_bytes - first + 1);
    if (pin && count != pin_count)
        return -TU_EAGAIN;
    for (unsigned n = 0; n < count; ++n) {
        const auto* r = find(*this, first + n);
        if (!r || !r->active)
            return -TU_EAGAIN;
        unsigned covered = n ? 0 : offset % page_bytes;
        const auto end = n + 1 < count ? page_bytes : offset + bytes - (first + n) * page_bytes;
        if (end > r->valid)
            return -TU_EAGAIN;
        for (unsigned i = 0; i < r->layout.count; ++i) {
            const auto& e = r->layout.extents[i];
            if (e.offset > covered)
                break;
            if (e.offset + e.bytes > covered)
                covered = e.offset + e.bytes;
        }
        if (covered < end)
            return -TU_EAGAIN;
    }

    // A speculative window may use spare dirty credits only. Under
    // pressure return to the single-page path before throttling or I/O.
    const bool speculative = pin && count > 1;
    unsigned token;
    if (speculative) {
        if (cache::begin_shared_publication(*domain->backing(), count, token, domain->epoch()))
            return -TU_EAGAIN;
    } else if (auto error = domain->reserve(count))
        return error;
    auto enroll = [&]() -> long {
        if (auto error = admit_overwrite(context))
            return error;
        // The whole window is resident and pinned under the domain gate.
        // An older journal snapshot no longer covers a subsequent store
        // or a writable PTE. Force ordinary journal-data writeback to take
        // a fresh snapshot before any page in this window can retire.
        if (logs_data())
            for (unsigned i = 0; i < count; ++i)
                find(*this, first + i)->captured = false;
        return 0;
    };
    auto apply = [&]() -> long {
        if (count > 1 || transfer) {
            cache::ResidentBatch batch;
            if (auto error = batch.acquire(cache, first, count))
                return error;
            if (transfer)
                return batch.transfer(
                    *transfer, position, offset % page_bytes, bytes, &enroll,
                    [](void* p) { return (*static_cast<decltype(enroll)*>(p))(); });
            if (auto error = enroll())
                return error;
            if (pin) {
                if (auto error = batch.writable_frames(pin, count))
                    return error;
                remember_writable(first, count);
                return 0;
            }
            return batch.store(offset % page_bytes, data, bytes);
        }
        cache::Lease lease;
        if (auto error = cache::acquire_resident(cache, first, lease))
            return error;
        if (auto error = enroll())
            return error;
        auto* target = lease.writable();
        if (!target)
            return -TU_EIO;
        if (pin) {
            if (!lease.pin_frame(*pin))
                return -TU_EIO;
            remember_writable(first, count);
        } else {
            x86::copy_ram(target + offset % page_bytes, data, bytes);
        }
        return 0;
    };
    const auto result = apply();
    if (speculative)
        cache::end_shared_publication(*domain->backing(), count, token);
    else
        cache::end_publication(*domain->backing());
    if (!result && !pin)
        schedule_writes();
    return result;
}

long Source::writable(uint64_t page, cache::FramePin* pins, unsigned& count) {
    if (!pins || !count || count > cache::io_pages)
        return -TU_EINVAL;
    if (!admit_write || !domain->writer)
        return -TU_EROFS;
    if (!size || page > (size - 1) / 4096)
        return -TU_EINVAL;
    const auto requested = count;
    count = 1;
    if (requested > 1 && page < size / cache::page_size) {
        const auto full = size / cache::page_size - page;
        const auto n = full < requested ? unsigned(full) : requested;
        if (n > 1) {
            const auto e =
                overwrite(page * cache::page_size, n * cache::page_size, nullptr, pins, n);
            if (!e) {
                count = n;
                return 0;
            }
            if (e != -TU_EAGAIN)
                return e;
        }
    }
    auto& pin = pins[0];
    const auto bytes = size - page * 4096 < 4096 ? size - page * 4096 : 4096;
    if (admit_overwrite) {
        const auto result = overwrite(page * 4096, bytes, nullptr, &pin, 1);
        if (result != -TU_EAGAIN)
            return result;
    }
    cache::Lease lease;
    if (auto error = acquire(page, lease))
        return error;
    // Snapshot while the source lease still pins the canonical cache page.
    x86::copy_ram(domain->admission, lease.data(), cache::page_size);
    lease.reset();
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
    if (ok && logs_data())
        find(*this, page)->captured = false;
    if (ok)
        remember_writable(page, 1);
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
    if (domain->sync_transaction)
        return domain->sync_transaction(domain->transaction);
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
        if (auto error = protect_writes())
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
    if (auto error = protect_writes())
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
    if (cache.mappings.count() || discard() || !page_index.empty() ||
        cache::invalidate(cache, 0, UINT64_MAX / 4096 + 1))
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
