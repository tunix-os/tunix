#include <kernel/partition_view.hpp>
#include <kernel/partition_media.hpp>
#include <kernel/file_pages.hpp>
#include <kernel/block_observation.hpp>
#include <tunix/abi.h>
#include <kernel/heap.hpp>
#include <new>

namespace kernel::partition {
ReadOnlyView::~ReadOnlyView() {
    reset();
}

void ReadOnlyView::reset() {
    if (volume_) {
        if (auto error = release_volume(*volume_)) {
            abandon_volume(*volume_, error);
        }
        volume_ = nullptr;
    } else {
        block::observation::withdraw(observation_);
        if (backing_) {
            cache::drain_readahead(*backing_);
            cache::thaw(*backing_);
        }
    }
    observation_ = owner_ = selected_observation_ = 0;
    device_ = nullptr;
    auto* old = backing_;
    backing_ = nullptr;
    extent_ = {};
    sector_bytes_ = 0;
    cache::release(old);
}

long ReadOnlyView::open_disk(const block::Device& device) {
    if (backing_)
        return -TU_EBUSY;
    const auto& g = device.geometry;
    if (!g.sector_bytes || g.sectors > UINT64_MAX / g.sector_bytes ||
        g.sectors * g.sector_bytes % cache::page_size)
        return -TU_ENOTSUP;
    auto* backing = cache::block_object(device);
    if (!backing)
        return -TU_ENOMEM;
    const auto error = cache::freeze(*backing);
    if (error) {
        cache::release(backing);
        return error;
    }
    extent_ = {0, g.sectors * g.sector_bytes};
    sector_bytes_ = g.sector_bytes;
    backing_ = backing;
    device_ = &device;
    return 0;
}

long ReadOnlyView::open_partition(const block::Device& device, unsigned number) {
    if (backing_)
        return -TU_EBUSY;
    if (!device.geometry.writable || !device.geometry.flush) {
        ReadOnlyView disk;
        if (auto error = disk.open_disk(device))
            return error;

        struct Discovery {
            Workspace work;
            Catalog catalog;
        };

        void* storage = memory::allocate(sizeof(Discovery), alignof(Discovery));
        if (!storage)
            return -TU_ENOMEM;
        auto* scratch = new (storage) Discovery{};
        auto& catalog = scratch->catalog;
        const auto found = disk.discover(scratch->work, catalog);
        long result = found == Error::none ? -TU_ENOENT : -TU_EINVAL;
        if (found == Error::none)
            for (unsigned i = 0; i < catalog.count; ++i)
                if (catalog.entries[i].number == number)
                    result = disk.slice(catalog.entries[i], *this);
        scratch->~Discovery();
        memory::deallocate(scratch);
        return result;
    }
    const auto error = acquire_volume(device, number, false, volume_, backing_, extent_, owner_,
                                      observation_, selected_observation_);
    if (!error) {
        device_ = &device;
        sector_bytes_ = device.geometry.sector_bytes;
    }
    return error;
}

uint64_t ReadOnlyView::describe_filesystem(unsigned type, uint64_t device) {
    block::observation::filesystem(selected_observation_, type, device);
    return selected_observation_;
}

Error ReadOnlyView::discover(Workspace& scratch, Catalog& output) {
    if (!backing_ || volume_ || extent_.offset ||
        extent_.bytes != device_->geometry.sectors * sector_bytes_)
        return Error::invalid; // A slice is not the whole-disk discovery source.
    const auto error = partition::discover(reader(), scratch, output, volume_geometry(*device_));
    uint64_t next = 0;
    if (error == Error::none)
        next = block::observation::publish(*device_, output, false);
    else
        block::observation::failed(observation_);
    // Acquire the new shared reference before returning the old one, preserving
    // IDs when the same frozen epoch is described repeatedly.
    block::observation::withdraw(observation_);
    observation_ = next;
    return error;
}

long ReadOnlyView::slice(const Entry& entry, ReadOnlyView& output) const {
    if (!backing_ || output.backing_)
        return -TU_EINVAL;
    Extent relative;
    if (extent(reader(), entry, relative) != Error::none)
        return -TU_EINVAL;
    uint64_t absolute;
    if (!translate(extent_, relative.offset, relative.bytes, absolute))
        return -TU_EINVAL;
    if (volume_)
        retain_volume(*volume_);
    else if (const auto error = cache::freeze(*backing_))
        return error;
    if (!volume_ && observation_ && !block::observation::retain(observation_)) {
        cache::thaw(*backing_);
        return -TU_EOVERFLOW;
    }
    cache::retain(*backing_);
    output.extent_ = {absolute, relative.bytes};
    output.sector_bytes_ = sector_bytes_;
    output.backing_ = backing_;
    output.device_ = device_;
    output.observation_ = observation_;
    output.volume_ = volume_;
    output.owner_ = owner_;
    output.selected_observation_ = selected_observation_;
    return 0;
}

long ReadOnlyView::read(uint64_t offset, void* output, size_t bytes) const {
    uint64_t absolute;
    if (!backing_ || (!output && bytes) || !translate(extent_, offset, bytes, absolute))
        return -TU_EINVAL;
    return cache::read(*backing_, absolute, output, bytes, owner_, extent_.offset + extent_.bytes);
}

Reader ReadOnlyView::reader() const {
    return {const_cast<ReadOnlyView*>(this), sector_bytes_ ? extent_.bytes / sector_bytes_ : 0,
            sector_bytes_, [](void* p, uint64_t offset, void* out, size_t bytes) {
                return !static_cast<const ReadOnlyView*>(p)->read(offset, out, bytes);
            }};
}
}

namespace kernel::partition {
WritableView::~WritableView() {
    if (!backing_)
        return;
    if (const auto error = close()) {
        if (volume_)
            abandon_volume(*volume_, error);
        else {
            // Legacy abandoned whole-disk writers retain their uncertain epoch.
            cache::poison(*backing_, error);
            block::observation::failed(observation_);
        }
        cache::release(backing_);
    }
}

long WritableView::open_disk(const block::Device& device) {
    if (backing_)
        return -TU_EBUSY;
    const auto& g = device.geometry;
    if (!g.writable)
        return -TU_EROFS;
    if (!g.flush || !g.sector_bytes || g.sectors > UINT64_MAX / g.sector_bytes ||
        g.sectors * g.sector_bytes % cache::page_size)
        return -TU_ENOTSUP;
    auto* backing = cache::block_object(device);
    if (!backing)
        return -TU_ENOMEM;
    uint64_t owner;
    if (auto error = cache::claim(*backing, owner)) {
        cache::release(backing);
        return error;
    }
    backing_ = backing;
    device_ = &device;
    owner_ = owner;
    extent_ = {0, g.sectors * g.sector_bytes};
    sector_bytes_ = g.sector_bytes;
    return 0;
}

long WritableView::open_partition(const block::Device& device, unsigned number) {
    if (backing_)
        return -TU_EBUSY;
    const auto error = acquire_volume(device, number, true, volume_, backing_, extent_, owner_,
                                      observation_, selected_observation_);
    if (!error) {
        selected_ = true;
        device_ = &device;
        sector_bytes_ = device.geometry.sector_bytes;
    }
    return error;
}

Error WritableView::discover(Workspace& scratch, Catalog& output) {
    if (!backing_ || selected_)
        return Error::invalid;
    block::observation::withdraw(observation_);
    observation_ = 0;
    const auto error = partition::discover(reader(), scratch, output, volume_geometry(*device_));
    if (error == Error::none)
        observation_ = block::observation::publish(*device_, output);
    return error;
}

uint64_t WritableView::describe_filesystem(unsigned type, uint64_t mount_device) {
    block::observation::filesystem(selected_observation_, type, mount_device);
    return selected_observation_;
}

long WritableView::select(const Entry& entry) {
    if (!backing_ || selected_)
        return -TU_EINVAL;
    Extent relative;
    if (extent(reader(), entry, relative) != Error::none)
        return -TU_EINVAL;
    selected_observation_ = block::observation::select(observation_, entry);
    if (observation_ && !selected_observation_) {
        // A manually supplied extent must not attach a different catalog row.
        block::observation::withdraw(observation_);
        observation_ = 0;
    }
    extent_ = relative;
    selected_ = true;
    return 0;
}

long WritableView::read(uint64_t offset, void* output, size_t bytes) const {
    uint64_t absolute;
    if (!backing_ || (!output && bytes) || !translate(extent_, offset, bytes, absolute))
        return -TU_EINVAL;
    if (files)
        return files->route_read(offset, output, bytes);
    return cache::read(*backing_, absolute, output, bytes, owner_, extent_.offset + extent_.bytes);
}

long WritableView::write(uint64_t offset, const void* input, size_t bytes,
                         file_pages::Source* dependency_owner) {
    uint64_t absolute;
    if (!backing_ || (!input && bytes) || !translate(extent_, offset, bytes, absolute))
        return -TU_EINVAL;
    if (bytes && !selected_) {
        // Whole-medium writers can change partition metadata. Invalidate before
        // the first cache mutation; selected views cannot reach the table.
        block::observation::withdraw(observation_);
        observation_ = 0;
    }
    // Publication retains dependency proof even if pressure completes/reclaims
    // the physical cache page before an explicit inode synchronization.
    if (files && files->metadata_dependencies && bytes) {
        if (dependency_owner && dependency_owner->domain == files) {
            dependency_owner->sync_ranges.add(absolute / 4096,
                                              (absolute % 4096 + bytes + 4095) / 4096);
        } else {
            __atomic_store_n(&files->full_sync_required, true, __ATOMIC_RELEASE);
        }
    }
    return files ? files->route_write(offset, input, bytes)
                 : cache::store(*backing_, absolute, input, bytes, owner_);
}

long WritableView::begin_edit(unsigned pages) {
    if (pages > UINT32_MAX / 2)
        return -TU_E2BIG;
    // A filesystem block may straddle two physical cache pages.
    if (files)
        return files->reserve(pages * (extent_.offset % cache::page_size ? 2 : 1));
    return backing_ ? cache::begin_publication(
                          *backing_, pages * (extent_.offset % cache::page_size ? 2 : 1), owner_)
                    : -TU_EINVAL;
}

void WritableView::end_edit() {
    cache::end_publication(*backing_);
}

long WritableView::flush() {
    return files ? files->sync() : backing_ ? cache::flush(*backing_, owner_) : -TU_EINVAL;
}

long WritableView::close() {
    if (!backing_)
        return 0;
    // The inode domain owns the mask callback lifetime. Its destructor withdraws
    // that callback before this view may release the physical writer epoch.
    if (files)
        return -TU_EBUSY;
    cache::drain_readahead(*backing_);
    const auto first = extent_.offset / 4096;
    const auto count = (extent_.offset + extent_.bytes + 4095) / 4096 - first;
    if (auto error = volume_ ? cache::flush_range(*backing_, first, count, owner_) : flush()) {
        block::observation::failed(observation_);
        return error;
    }
    if (volume_) {
        if (auto error = release_volume(*volume_))
            return error;
        volume_ = nullptr;
        auto* old = backing_;
        backing_ = nullptr;
        owner_ = observation_ = selected_observation_ = 0;
        extent_ = {};
        sector_bytes_ = 0;
        selected_ = false;
        device_ = nullptr;
        cache::release(old);
        return 0;
    }
    // Clear descriptive claims before another writer can acquire this medium.
    block::observation::withdraw(observation_);
    observation_ = selected_observation_ = 0;
    if (auto error = cache::unclaim(*backing_, owner_))
        return error;
    auto* old = backing_;
    backing_ = nullptr;
    owner_ = 0;
    extent_ = {};
    sector_bytes_ = 0;
    selected_ = false;
    device_ = nullptr;
    cache::release(old);
    return 0;
}

void WritableView::poison(long error) {
    block::observation::failed(observation_);
    if (backing_)
        cache::poison(*backing_, error);
}

Reader WritableView::reader() const {
    return {const_cast<WritableView*>(this), sector_bytes_ ? extent_.bytes / sector_bytes_ : 0,
            sector_bytes_, [](void* p, uint64_t offset, void* out, size_t bytes) {
                return !static_cast<const WritableView*>(p)->read(offset, out, bytes);
            }};
}
}
