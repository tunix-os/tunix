// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/partition_media.hpp>
#include <kernel/stable_index.hpp>
#include <kernel/partition_view.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/block_observation.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <tunix/abi.h>
#include <new>

namespace kernel::partition {
namespace {
struct Medium;

struct Slot {
    thread::Mutex gate;
    Medium* medium = nullptr;
};

constinit StableIndex<Slot> slots;

template <class T> T* make() {
    void* p = memory::allocate(sizeof(T), alignof(T));
    return p ? new (p) T{} : nullptr;
}

template <class T> void destroy(T* p) {
    p->~T();
    memory::deallocate(p);
}

/** Catalog/epoch survive until the last lease. The sorted interval index is
 * edited under both the device-local gate and physical writeback exclusion.
 * Mask readers already own writeback, so domain pointers need no extra pins. */
struct Medium {
    Slot* slot = nullptr;
    const block::Device* device = nullptr;
    cache::Object* backing = nullptr;
    uint64_t epoch = 0, observation = 0;
    Catalog catalog{};
    OwnedArray<VolumeLease*> leases;
    unsigned count = 0;
    bool ready = false, retiring = false;
};

Slot* locate(const block::Device& device) {
    return block::device(device.index) == &device ? slots.prepare(device.index) : nullptr;
}

struct Guard {
    thread::Mutex& lock;

    explicit Guard(thread::Mutex& m) : lock(m) {
        if (!lock.lock())
            debug::panic("volume", "non-sleepable admission");
    }

    ~Guard() {
        lock.unlock();
    }
};

unsigned masks(void*, uint64_t);
}

struct VolumeLease {
    Medium* medium = nullptr;
    Extent extent{};
    file_pages::Domain* domain = nullptr;
    unsigned references = 1;
    uint64_t selected = 0;
    bool abandoned = false;
};

namespace {
long release_locked(VolumeLease&);
long reap(Slot&);

unsigned masks(void* context, uint64_t page) {
    auto& medium = *static_cast<Medium*>(context);
    const uint64_t begin = page * cache::page_size, end = begin + cache::page_size;
    // Find the first interval whose end exceeds the page's beginning. An odd
    // partition boundary can expose sectors from several disjoint domains.
    unsigned low = 0, high = medium.count;
    while (low < high) {
        const unsigned at = (low + high) / 2;
        const auto& range = medium.leases[at]->extent;
        if (range.offset + range.bytes <= begin)
            low = at + 1;
        else
            high = at;
    }
    unsigned result = 0;
    for (; low < medium.count; ++low) {
        auto& lease = *medium.leases[low];
        if (lease.extent.offset >= end)
            break;
        if (lease.domain)
            result |= lease.domain->owned_mask(page);
    }
    return result;
}

void install(Medium& medium) {
    medium.backing->mask_context = &medium;
    medium.backing->owned_sectors = masks;
}

// No leases remain. The caller serializes this disk, but not IO on other disks.
// Callback withdrawal precedes releasing the epoch, preventing a new raw owner
// from observing the old router during its own Domain::bind.
long retire(Medium& medium) {
    auto& b = *medium.backing;
    cache::drain_readahead(b);
    if (auto error = cache::flush(b, medium.epoch))
        return error;
    {
        Guard gate(b.writeback);
        b.mask_context = nullptr;
        b.owned_sectors = nullptr;
    }
    // Invalidate observations before raw requests can regain media ownership.
    // A refused owner release leaves a closing session, not a stale catalog.
    block::observation::withdraw(medium.observation);
    medium.observation = 0;
    medium.retiring = true;
    if (auto error = cache::unclaim(b, medium.epoch, true)) {
        Guard gate(b.writeback);
        install(medium);
        return error;
    }
    medium.slot->medium = nullptr;
    cache::release(medium.backing);
    destroy(&medium);
    return 0;
}

long create(Slot& slot, const block::Device& device, Error* reason = nullptr) {
    auto* medium = make<Medium>();
    if (!medium)
        return -TU_ENOMEM;
    medium->slot = &slot;
    medium->device = &device;
    medium->backing = cache::block_object(device);
    long error = medium->backing ? cache::claim(*medium->backing, medium->epoch) : -TU_ENOMEM;
    if (error) {
        cache::release(medium->backing);
        destroy(medium);
        return error;
    }
    slot.medium = medium; // Retain uncertain cleanup even when discovery fails.
    {
        Guard gate(medium->backing->writeback);
        if (medium->backing->mask_context)
            debug::panic("volume", "occupied mask router");
        install(*medium);
    }
    auto* scratch = make<Workspace>();
    if (!scratch)
        error = -TU_ENOMEM;
    else {
        const Reader reader{medium, device.geometry.sectors, device.geometry.sector_bytes,
                            [](void* p, uint64_t offset, void* data, size_t bytes) {
                                auto& m = *static_cast<Medium*>(p);
                                return !cache::read(*m.backing, offset, data, bytes, m.epoch);
                            }};
        const auto result = discover(reader, *scratch, medium->catalog, volume_geometry(device));
        if (result != Error::none) {
            if (reason)
                *reason = result;
            error = -TU_EINVAL;
        }
        destroy(scratch);
    }
    if (!error && !medium->leases.ensure(medium->catalog.count))
        error = -TU_ENOMEM;
    if (!error) {
        medium->observation = block::observation::publish(device, medium->catalog);
        if (!medium->observation)
            error = -TU_ENOSPC;
    }
    if (error) {
        // A transient retirement refusal retains the claim for a later retry;
        // an allocation/parser error is not a physical-media failure.
        (void)retire(*medium);
    } else {
        medium->ready = true;
    }
    return error;
}
}

long acquire_volume(const block::Device& device, unsigned number, bool writable,
                    VolumeLease*& output, cache::Object*& backing, Extent& extent, uint64_t& epoch,
                    uint64_t& observation, uint64_t& selected) {
    if (output)
        return -TU_EINVAL;
    const auto& g = device.geometry;
    if (!g.writable || !g.flush || !g.sector_bytes || g.sectors > UINT64_MAX / g.sector_bytes)
        return writable && !g.writable ? -TU_EROFS : -TU_ENOTSUP;
    auto* slot = locate(device);
    if (!slot)
        return -TU_ENODEV;
    Guard gate(slot->gate);
    if (auto error = reap(*slot))
        return error;
    if (slot->medium && (!slot->medium->ready || slot->medium->retiring)) {
        if (slot->medium->count)
            return -TU_EAGAIN;
        if (auto error = retire(*slot->medium))
            return error;
    }
    if (!slot->medium)
        if (auto error = create(*slot, device))
            return error;
    auto& medium = *slot->medium;
    if (const auto error = __atomic_load_n(&medium.backing->failure, __ATOMIC_ACQUIRE))
        return error;
    const Entry* entry = nullptr;
    for (unsigned i = 0; i < medium.catalog.count; ++i)
        if (medium.catalog.entries[i].number == number)
            entry = &medium.catalog.entries[i];
    Extent range{};
    const Reader geometry{&medium, g.sectors, g.sector_bytes,
                          [](void* p, uint64_t offset, void* data, size_t bytes) {
                              auto& m = *static_cast<Medium*>(p);
                              return !cache::read(*m.backing, offset, data, bytes, m.epoch);
                          }};
    long error = !entry                                                      ? -TU_ENOENT
                 : partition::extent(geometry, *entry, range) != Error::none ? -TU_EINVAL
                                                                             : 0;
    for (unsigned i = 0; i < medium.count && !error; ++i) {
        const auto& old = medium.leases[i]->extent;
        if (range.offset < old.offset + old.bytes && old.offset < range.offset + range.bytes)
            error = -TU_EBUSY;
    }
    auto* lease = error ? nullptr : make<VolumeLease>();
    if (!error && !lease)
        error = -TU_ENOMEM;
    if (error) {
        if (!medium.count)
            (void)retire(medium);
        return error;
    }
    lease->medium = &medium;
    lease->extent = range;
    lease->selected = block::observation::select(medium.observation, *entry);
    if (!lease->selected) {
        destroy(lease);
        if (!medium.count)
            (void)retire(medium);
        return -TU_ENOSPC;
    }
    {
        Guard writeback(medium.backing->writeback);
        unsigned index = medium.count;
        while (index && medium.leases[index - 1]->extent.offset > range.offset) {
            medium.leases[index] = medium.leases[index - 1];
            --index;
        }
        medium.leases[index] = lease;
        ++medium.count;
    }
    cache::retain(*medium.backing); // This view owns an independent backing pin.
    output = lease;
    backing = medium.backing;
    extent = range;
    epoch = medium.epoch;
    observation = medium.observation;
    selected = lease->selected;
    return 0;
}

long inspect(const block::Device& device, long (*probe)(void*, const Reader&, const Catalog&),
             void* context, Error* reason) {
    if (reason)
        *reason = Error::none;
    // Immutable/non-flushable media use the existing frozen-reader contract;
    // administrative observation does not require write capability on a disk.
    if (!device.geometry.writable || !device.geometry.flush) {
        if (!probe)
            return -TU_EINVAL;

        struct Discovery {
            Workspace workspace;
            Catalog catalog;
        };

        auto* scratch = make<Discovery>();
        if (!scratch)
            return -TU_ENOMEM;
        ReadOnlyView disk;
        long result = disk.open_disk(device);
        if (!result) {
            const auto error = disk.discover(scratch->workspace, scratch->catalog);
            if (reason)
                *reason = error;
            result =
                error == Error::none ? probe(context, disk.reader(), scratch->catalog) : -TU_EINVAL;
        }
        destroy(scratch);
        return result;
    }
    auto* slot = locate(device);
    if (!slot || !probe)
        return -TU_EINVAL;
    Guard gate(slot->gate);
    if (auto error = reap(*slot))
        return error;
    if (slot->medium && (!slot->medium->ready || slot->medium->retiring)) {
        if (slot->medium->count)
            return -TU_EAGAIN;
        if (auto error = retire(*slot->medium))
            return error;
    }
    if (!slot->medium)
        if (auto error = create(*slot, device, reason))
            return error;
    auto& m = *slot->medium;
    const Reader reader{&m, device.geometry.sectors, device.geometry.sector_bytes,
                        [](void* p, uint64_t offset, void* data, size_t bytes) {
                            auto& medium = *static_cast<Medium*>(p);
                            return !cache::read(*medium.backing, offset, data, bytes, medium.epoch);
                        }};
    const auto result = probe(context, reader, m.catalog);
    if (!m.count) {
        const auto error = retire(m);
        if (!result)
            return error;
    }
    return result;
}

void retain_volume(VolumeLease& lease) {
    Guard gate(lease.medium->slot->gate);
    if (lease.references == UINT32_MAX)
        debug::panic("volume", "lease overflow");
    ++lease.references;
}

namespace {
long release_locked(VolumeLease& lease) {
    auto& medium = *lease.medium;
    if (lease.references > 1) {
        --lease.references;
        return 0;
    }
    if (lease.domain)
        return -TU_EBUSY;
    // A final close can fail without losing the original view/claim. Retire
    // while it remains indexed; there is no domain left to mask any sectors.
    if (medium.count == 1) {
        if (auto error = retire(medium))
            return error;
    } else {
        Guard writeback(medium.backing->writeback);
        unsigned at = 0;
        while (at < medium.count && medium.leases[at] != &lease)
            ++at;
        if (at == medium.count)
            debug::panic("volume", "lost lease");
        for (unsigned i = at + 1; i < medium.count; ++i)
            medium.leases[i - 1] = medium.leases[i];
        --medium.count;
    }
    block::observation::unselect(lease.selected);
    destroy(&lease);
    return 0;
}

long reap(Slot& slot) {
    while (slot.medium) {
        auto& medium = *slot.medium;
        VolumeLease* abandoned = nullptr;
        for (unsigned i = 0; i < medium.count; ++i)
            if (medium.leases[i]->abandoned) {
                abandoned = medium.leases[i];
                break;
            }
        if (!abandoned)
            return 0;
        const auto first = abandoned->extent.offset / cache::page_size;
        const auto end =
            (abandoned->extent.offset + abandoned->extent.bytes + cache::page_size - 1) /
            cache::page_size;
        if (auto error = cache::flush_range(*medium.backing, first, end - first, medium.epoch))
            return error;
        if (auto error = release_locked(*abandoned))
            return error;
    }
    return 0;
}
}

long release_volume(VolumeLease& lease) {
    Guard gate(lease.medium->slot->gate);
    return release_locked(lease);
}

void abandon_volume(VolumeLease& lease, long error) {
    auto& medium = *lease.medium;
    Guard gate(medium.slot->gate);
    if (lease.references != 1 || lease.domain)
        debug::panic("volume", "abandoning live domain or shared lease");
    lease.abandoned = true;
    if (error != -TU_EAGAIN && error != -TU_EBUSY && error != -TU_EINTR) {
        cache::poison(*medium.backing, error);
        block::observation::failed(medium.observation);
    }
}

void volume_domain(VolumeLease& lease, file_pages::Domain* domain) {
    if (domain && lease.domain)
        debug::panic("volume", "duplicate domain");
    lease.domain = domain;
}
}
