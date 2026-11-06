#include <kernel/tuning.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/block_cache.hpp>
#include <kernel/partition_view.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>
#include <new>
#include <tunix/abi.h>

namespace kernel::file_pages {
struct Domain::Alias {
    Alias* next = nullptr;
    Resident* resident = nullptr;
    uint64_t sector = 0;
    unsigned offset = 0;
};

struct Resident {
    Source* source;
    uint64_t page;
    Layout layout;
    Resident* next = nullptr;
    Resident* previous = nullptr;
    Resident* hash_next = nullptr;
    Resident* domain_next = nullptr;
    Resident* domain_previous = nullptr;
    Domain::Alias aliases[8]{};
    unsigned aliases_used = 0;
};

namespace {
unsigned hash(uint64_t sector) {
    return unsigned((sector ^ (sector >> 10)) & 1023);
}

Domain::Alias* alias(Domain& domain, uint64_t sector) {
    for (auto* a = domain.aliases[hash(sector)]; a; a = a->next)
        if (a->sector == sector)
            return a;
    return nullptr;
}

Resident* find(Source& source, uint64_t page) {
    for (auto* r = source.index[page % 64]; r; r = r->hash_next)
        if (r->page == page)
            return r;
    return nullptr;
}

long attach(Resident& resident) {
    auto& d = *resident.source->domain;
    if (!d.writer)
        return 0; // Frozen sources cannot have independently writable aliases.
    auto& physical = *d.backing();
    if (!physical.writeback.lock())
        return -TU_EINTR;

    struct Unlock {
        thread::Mutex& m;

        ~Unlock() {
            m.unlock();
        }
    } unlock{physical.writeback};

    LockedIrq lock(d.alias_lock);
    for (unsigned e = 0; e < resident.layout.count; ++e) {
        const auto& extent = resident.layout.extents[e];
        for (unsigned i = 0; i < extent.bytes; i += 512) {
            const auto sector = (d.base() + extent.disk + i) / 512;
            if (alias(d, sector))
                return -TU_EIO; // Cross-linked writable files are not admitted.
        }
    }
    for (unsigned e = 0; e < resident.layout.count; ++e) {
        const auto& extent = resident.layout.extents[e];
        for (unsigned i = 0; i < extent.bytes; i += 512) {
            auto& a = resident.aliases[resident.aliases_used++];
            a = {nullptr, &resident, (d.base() + extent.disk + i) / 512, extent.offset + i};
            auto& head = d.aliases[hash(a.sector)];
            a.next = head;
            head = &a;
        }
    }
    return 0;
}

void detach(Resident& resident) {
    auto& d = *resident.source->domain;
    if (!d.writer)
        return;
    // No whole-page physical write can retain a pre-retirement ownership mask.
    if (!d.backing()->writeback.lock())
        debug::panic("file-cache", "alias retirement context");
    {
        LockedIrq lock(d.alias_lock);
        for (unsigned i = 0; i < resident.aliases_used; ++i) {
            auto& a = resident.aliases[i];
            auto** link = &d.aliases[hash(a.sector)];
            while (*link && *link != &a)
                link = &(*link)->next;
            if (!*link)
                debug::panic("file-cache", "lost sector owner");
            *link = a.next;
        }
    }
    d.backing()->writeback.unlock();
}

long fill(void* context, uint64_t page, void* output) {
    auto& s = *static_cast<Source*>(context);
    auto& d = *s.domain;
    if (page > UINT64_MAX / 4096 || page * 4096 >= s.size)
        return -TU_ENXIO;
    if (find(s, page))
        return -TU_EIO;
    const auto residency_limit = tuning::get(tuning::file_pages);
    while (d.pages >= residency_limit)
        if (auto error = d.trim_one())
            return error;
    auto* storage = memory::allocate(sizeof(Resident));
    if (!storage)
        return -TU_ENOMEM;
    auto* r = new (storage) Resident{&s, page, {}};
    long error = 0;
    if (d.prepared_source == &s && page >= d.prepared_first &&
        page - d.prepared_first < d.prepared_count)
        r->layout = d.prepared_layouts[page - d.prepared_first];
    else
        error = s.layout(s.context, page, r->layout);
    if (!error && !r->layout.valid())
        error = -TU_EIO;
    // Dirty physical bytes become durable before their ownership changes. Clean
    // metadata neighbors stay resident but their owned sectors are never written.
    if (!error && d.writer && __atomic_load_n(&d.backing()->dirty_pages, __ATOMIC_ACQUIRE))
        error = cache::flush(*d.backing(), d.epoch());
    auto* out = static_cast<uint8_t*>(output);
    for (unsigned i = 0; i < 4096; ++i)
        out[i] = 0;
    for (unsigned i = 0; !error && i < r->layout.count; ++i) {
        const auto& e = r->layout.extents[i];
        if (!e.bytes || e.offset >= 4096 || e.bytes > 4096 - e.offset || e.disk % 512 ||
            e.bytes % 512 || e.offset % 512) {
            error = -TU_EIO;
            break;
        }
        error = d.raw_read(e.disk, out + e.offset, e.bytes);
    }
    const auto tail = s.size - page * 4096;
    if (tail < 4096)
        for (unsigned i = unsigned(tail); i < 4096; ++i)
            out[i] = 0;
    if (!error)
        error = attach(*r);
    if (error) {
        r->~Resident();
        memory::deallocate(r);
        return error;
    }
    r->hash_next = s.index[page % 64];
    s.index[page % 64] = r;
    r->next = s.pages;
    if (s.pages)
        s.pages->previous = r;
    s.pages = r;
    r->domain_next = d.resident;
    if (d.resident)
        d.resident->domain_previous = r;
    else
        d.oldest = r;
    d.resident = r;
    ++d.pages;
    // A fully owned physical page carries no unique metadata. Drop its clean
    // read shadow instead of charging two resident copies for canonical data.
    // In-flight speculative reads may retain it briefly; retirement still
    // invalidates such shadows before ownership can be relinquished.
    if (d.writer)
        for (unsigned i = 0; i < r->layout.count; ++i) {
            const auto& extent = r->layout.extents[i];
            const auto begin = d.base() + extent.disk;
            const auto end = begin + extent.bytes;
            for (auto page = begin / 4096; page <= (end - 1) / 4096; ++page)
                if (d.owned_mask(page) == 255)
                    (void)cache::invalidate(*d.backing(), page, 1, d.epoch(), false);
        }
    return 0;
}

long write_page(void* context, uint64_t page, const void* input) {
    auto& s = *static_cast<Source*>(context);
    auto& d = *s.domain;
    auto* r = find(s, page);
    if (!r || page * 4096 >= s.size)
        return -TU_EIO;
    const auto* in = static_cast<const uint8_t*>(input);
    const auto valid = s.size - page * 4096 < 4096 ? s.size - page * 4096 : 4096;
    for (unsigned i = 0; i < 4096; ++i)
        d.staging[i] = i < valid ? in[i] : 0;
    for (unsigned i = 0; i < r->layout.count; ++i) {
        const auto& e = r->layout.extents[i];
        if (auto error = d.raw_write(e.disk, d.staging + e.offset, e.bytes))
            return error;
    }
    return 0;
}

long remove_page(Resident& r) {
    auto& s = *r.source;
    auto& d = *s.domain;
    if (auto error = user::revoke_file(s, r.page, 1, user::FileRevoke::evict))
        return error;
    // Synchronize owned file data before permitting physical sectors to be reused.
    if (auto error = user::revoke_file(s, 0, UINT64_MAX, user::FileRevoke::write_protect))
        return error;
    if (s.cache.dirty_pages && !s.dead)
        if (auto error = cache::flush_held(s.cache))
            return error;
    // Invalidate physical neighbors before removing their write masks. Old bytes
    // in those otherwise-clean buffers must never become authoritative again.
    if (d.writer) {
        if (__atomic_load_n(&d.backing()->dirty_pages, __ATOMIC_ACQUIRE))
            if (auto error = cache::flush(*d.backing(), d.epoch()))
                return error;
        for (unsigned i = 0; i < r.layout.count; ++i) {
            const auto& e = r.layout.extents[i];
            const auto start = d.base() + e.disk;
            auto error =
                cache::invalidate(*d.backing(), start / 4096,
                                  (start % 4096 + e.bytes + 4095) / 4096, d.epoch(), false);
            if (error == -TU_EBUSY) {
                // Only overlapping in-flight speculation needs draining. Future
                // queued reads see the already-fenced disk bytes; cancelling
                // unrelated forward windows here destroys streaming readahead.
                cache::drain_readahead(*d.backing());
                error = cache::invalidate(*d.backing(), start / 4096,
                                          (start % 4096 + e.bytes + 4095) / 4096, d.epoch(), false);
            }
            if (error)
                return error;
        }
    }
    if (auto error = cache::invalidate(s.cache, r.page, 1, 0, true, s.dead))
        return error;
    detach(r);
    auto** link = &s.index[r.page % 64];
    while (*link != &r)
        link = &(*link)->hash_next;
    *link = r.hash_next;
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
    r.~Resident();
    memory::deallocate(&r);
    return 0;
}
}

cache::Object* Domain::backing() const {
    return writer ? writer->backing_ : reader->backing_;
}

uint64_t Domain::base() const {
    return writer ? writer->extent_.offset : reader->extent_.offset;
}

uint64_t Domain::epoch() const {
    return writer ? writer->owner_ : 0;
}

void Domain::lock() {
    if (!gate.lock())
        debug::panic("file-cache", "invalid domain context");
}

void Domain::unlock() {
    gate.unlock();
}

Domain::~Domain() {
    if (sources || resident || oldest)
        debug::panic("file-cache", "live domain destruction");
    if (writer && writer->backing_) {
        auto& b = *backing();
        if (!b.writeback.lock())
            debug::panic("file-cache", "domain detach context");
        b.owned_sectors = nullptr;
        b.mask_context = nullptr;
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
    if (b.mask_context)
        debug::panic("file-cache", "duplicate writable domain");
    b.mask_context = this;
    b.owned_sectors = [](void* p, uint64_t page) {
        return static_cast<Domain*>(p)->owned_mask(page);
    };
    b.writeback.unlock();
}

void Domain::bind(const partition::ReadOnlyView& view, thread::Mutex& reservation) {
    reader = &view;
    mutations = &reservation;
}

unsigned Domain::owned_mask(uint64_t page) {
    LockedIrq guard(alias_lock);
    unsigned mask = 0;
    for (unsigned i = 0; i < 8; ++i)
        if (alias(*this, page * 8 + i))
            mask |= 1u << i;
    return mask;
}

long Domain::raw_read(uint64_t offset, void* output, size_t bytes) {
    // Used only during an ownership fill under domain exclusion. The physical
    // contents are read before installing the new sector masks.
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

long Domain::revoke_writers() {
    for (auto* s = sources; s; s = s->next)
        if (auto error = user::revoke_file(*s, 0, UINT64_MAX, user::FileRevoke::write_protect))
            return error;
    return 0;
}

long Domain::sync() {
    if (auto error = revoke_writers())
        return error;
    for (auto* s = sources; s; s = s->next)
        if (s->cache.dirty_pages)
            if (auto error = cache::flush_held(s->cache))
                return error;
    return writer ? cache::flush(*backing(), epoch()) : 0;
}

long Domain::reserve(unsigned count) {
    auto error = cache::begin_publication(*backing(), count, epoch());
    if (error == -TU_EAGAIN && !sync())
        error = cache::begin_publication(*backing(), count, epoch());
    return error;
}

long Domain::trim_one(Source* except) {
    // New fills enter at the head. Retire the oldest eligible residency, not
    // the page just consumed by a sequential reader (which would defeat reuse).
    auto* candidate = oldest;
    while (candidate && candidate->source == except)
        candidate = candidate->domain_previous;
    return candidate ? remove_page(*candidate) : -TU_EAGAIN;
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
        const auto at = a ? a->resident->page * 4096 + a->offset + within : absolute;
        // Coalesce identical owners/offsets, retaining the existing range-I/O path.
        while (amount < bytes && amount < 65536) {
            auto* next = alias(d, (absolute + amount) / 512);
            if (a ? (!next || next->resident->source != a->resident->source ||
                     next->resident->page * 4096 + next->offset != at + amount)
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
    if (d.prepared_source == this)
        d.prepared_count = 0;
    domain = &d;
    node = &n;
    context = c;
    size = length;
    layout = map;
    admit_write = admit;
    cache.writable = d.writer != nullptr;
    cache.managed = true;
    cache.budget_parent = d.writer ? d.backing() : nullptr;
    cache.read = fill;
    cache.write = write_page;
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
    cache.reclaim_page = [](void* p, uint64_t page) {
        auto& s = *static_cast<Source*>(p);
        if (!s.domain->gate.try_lock())
            return false;
        auto* r = find(s, page);
        const auto ok = !s.closed && r && !remove_page(*r);
        s.domain->unlock();
        return ok;
    };
    next = d.sources;
    d.sources = this;
}

long Source::acquire(uint64_t page, cache::Lease& lease) {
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
    if (!output || !count || count > 16 || first > UINT64_MAX / 4096 ||
        first >= (size / 4096 + bool(size % 4096)) ||
        count > (size / 4096 + bool(size % 4096)) - first)
        return -TU_EINVAL;
    for (unsigned i = 0; i < count; ++i) {
        if (auto error = layout(context, first + i, output[i]))
            return error;
        if (!output[i].valid())
            return -TU_EIO;
    }
    return 0;
}

long Source::prepare_write(uint64_t offset, size_t bytes) {
    if (offset > INT64_MAX || bytes > INT64_MAX - offset)
        return -TU_EFBIG;
    if (!bytes)
        return 0;
    const auto first = offset / 4096, last = (offset + bytes - 1) / 4096;
    bool relayout = offset > size || bytes > size - offset;
    for (auto page = first; !relayout && page <= last; ++page) {
        Layout result;
        if (auto error = map_range(page, 1, &result))
            return error;
        unsigned covered = 0;
        for (unsigned i = 0; i < result.count; ++i)
            covered += result.extents[i].bytes;
        const auto valid = size - page * 4096 < 4096 ? size - page * 4096 : 4096;
        relayout = covered < valid;
    }
    if (relayout) {
        // A sparse extension can also zero the former EOF tail. Preserve every
        // earlier page, but withdraw that tail before publishing its new bytes.
        const auto begin = offset > size ? size / 4096 : first;
        return retire_range(begin, last - begin + 1);
    }
    for (auto page = first; page <= last; ++page) {
        cache::Lease lease;
        if (auto error = acquire(page, lease))
            return error;
    }
    return 0;
}

namespace {
// Resolve a bounded logical run while the domain excludes extent changes. Warm
// only fully allocated, contiguous pages: holes and sub-page discontinuities
// retain the ordinary fill path. Physical buffers remain masked aliases, never
// the writable authority of a resident logical page.
void warm_run(Source& source, uint64_t first, unsigned maximum) {
    auto& domain = *source.domain;
    auto& backing = *domain.backing();
    if (!backing.read_pages || maximum < 2)
        return;
    if (maximum > backing.max_io_pages)
        maximum = backing.max_io_pages;
    uint64_t start = 0, next = 0;
    domain.prepared_source = &source;
    domain.prepared_first = first;
    domain.prepared_count = 0;
    const auto remaining = first < source.size / 4096 ? source.size / 4096 - first : 0;
    if (maximum > remaining)
        maximum = unsigned(remaining);
    if (!maximum || source.map_range(first, maximum, domain.prepared_layouts))
        return;
    unsigned pages = 0;
    for (; pages < maximum; ++pages) {
        const auto page = first + pages;
        if (page >= source.size / 4096 || find(source, page))
            break;
        const auto& layout = domain.prepared_layouts[pages];
        unsigned covered = 0;
        bool contiguous = true;
        for (unsigned i = 0; i < layout.count; ++i) {
            const auto& extent = layout.extents[i];
            const auto address = domain.base() + extent.disk;
            if (!pages && !i)
                start = next = address;
            if (extent.offset != covered || address != next) {
                contiguous = false;
                break;
            }
            covered += extent.bytes;
            next += extent.bytes;
        }
        if (!contiguous || covered != 4096)
            break;
        domain.prepared_count = pages + 1;
    }
    if (pages > 1 && !(start % 4096))
        (void)cache::warm(backing, start / 4096, pages, domain.epoch());
}
}

long Source::read(uint64_t offset, void* output, size_t bytes) {
    auto* out = static_cast<uint8_t*>(output);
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
    if (auto error = domain->reserve(1))
        return error;
    const auto error = acquire(page, lease);
    bool ok = !error && lease.writable() && lease.pin_frame(pin);
    cache::end_publication(*domain->backing());
    return error ? error : ok ? 0 : -TU_EIO;
}

long Source::retire_range(uint64_t first, uint64_t count) {
    if (count > UINT64_MAX - first)
        return -TU_EINVAL;
    if (!count)
        return 0;
    if (domain->prepared_source == this)
        domain->prepared_count = 0;
    for (auto* page = pages; page;) {
        auto* next = page->next;
        if (page->page >= first && page->page - first < count)
            if (auto error = remove_page(*page))
                return error;
        page = next;
    }
    return 0;
}

long Source::discard() {
    return retire_range(0, UINT64_MAX);
}

uint64_t Domain::length() const {
    return writer ? writer->extent_.bytes : reader ? reader->extent_.bytes : 0;
}

long Source::sync(uint64_t offset, size_t bytes) {
    if (!domain->writer)
        return 0;
    if (offset > domain->length() || bytes > domain->length() - offset)
        return -TU_EINVAL;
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
    if (mapping_count)
        debug::panic("file-cache", "live mappings at final retirement");
    dead = abandon_unlinked_data;
    if (mapping_count || discard() || cache::invalidate(cache, 0, UINT64_MAX / 4096 + 1))
        debug::panic("file-cache", "uncertain inode retirement");
    auto** link = &domain->sources;
    while (*link != this)
        link = &(*link)->next;
    *link = next;
    domain->unlock();
    // A background candidate can retain the object before trying the domain.
    // Closing admission and removing all indexed pages prevents new candidates.
    while (__atomic_load_n(&cache.references, __ATOMIC_ACQUIRE) != 1)
        thread::yield();
    domain = nullptr;
}
}
