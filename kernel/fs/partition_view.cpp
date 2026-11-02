#include <kernel/partition_view.hpp>
#include <kernel/block_observation.hpp>
#include <tunix/abi.h>

namespace kernel::partition {
ReadOnlyView::~ReadOnlyView() {
    reset();
}

void ReadOnlyView::reset() {
    block::observation::withdraw(observation_);
    observation_ = 0;
    device_ = nullptr;
    auto* old = backing_;
    backing_ = nullptr;
    extent_ = {};
    sector_bytes_ = 0;
    if (old)
        cache::thaw(*old);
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

Error ReadOnlyView::discover(Workspace& scratch, Catalog& output) {
    if (!backing_ || extent_.offset || extent_.bytes != device_->geometry.sectors * sector_bytes_)
        return Error::invalid; // A slice is not the whole-disk discovery source.
    const auto error = partition::discover(reader(), scratch, output);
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
    const auto error = cache::freeze(*backing_);
    if (error)
        return error;
    if (observation_ && !block::observation::retain(observation_)) {
        cache::thaw(*backing_);
        return -TU_EOVERFLOW;
    }
    cache::retain(*backing_);
    output.extent_ = {absolute, relative.bytes};
    output.sector_bytes_ = sector_bytes_;
    output.backing_ = backing_;
    output.device_ = device_;
    output.observation_ = observation_;
    return 0;
}

long ReadOnlyView::read(uint64_t offset, void* output, size_t bytes) const {
    uint64_t absolute;
    if (!backing_ || (!output && bytes) || !translate(extent_, offset, bytes, absolute))
        return -TU_EINVAL;
    auto* target = static_cast<uint8_t*>(output);
    // Hold only one page lease at a time. A failed multi-page read can have
    // copied a prefix; parsers must publish only after the entire read succeeds.
    while (bytes) {
        cache::Lease page;
        const auto error = cache::acquire(*backing_, absolute / cache::page_size, page);
        if (error)
            return error;
        const auto within = size_t(absolute % cache::page_size);
        const auto amount = bytes < cache::page_size - within ? bytes : cache::page_size - within;
        for (size_t i = 0; i < amount; ++i)
            target[i] = page.data()[within + i];
        target += amount;
        absolute += amount;
        bytes -= amount;
    }
    return 0;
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
    if (backing_ && close()) {
        // A failed/uncertain writer is not a read-only mount. The boot-owned
        // cache identity keeps the exclusive epoch and all dirty bytes retained.
        cache::poison(*backing_, -TU_EIO);
        block::observation::failed(observation_);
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

Error WritableView::discover(Workspace& scratch, Catalog& output) {
    if (!backing_ || selected_)
        return Error::invalid;
    block::observation::withdraw(observation_);
    observation_ = 0;
    const auto error = partition::discover(reader(), scratch, output);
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
    auto* target = static_cast<uint8_t*>(output);
    while (bytes) {
        cache::Lease page;
        if (auto error = cache::acquire(*backing_, absolute / cache::page_size, page, owner_))
            return error;
        const size_t within = absolute % cache::page_size;
        const auto amount = bytes < cache::page_size - within ? bytes : cache::page_size - within;
        for (size_t i = 0; i < amount; ++i)
            target[i] = page.data()[within + i];
        target += amount;
        absolute += amount;
        bytes -= amount;
    }
    return 0;
}

long WritableView::write(uint64_t offset, const void* input, size_t bytes) {
    uint64_t absolute;
    if (!backing_ || (!input && bytes) || !translate(extent_, offset, bytes, absolute))
        return -TU_EINVAL;
    if (bytes && !selected_) {
        // Whole-medium writers can change partition metadata. Invalidate before
        // the first cache mutation; selected views cannot reach the table.
        block::observation::withdraw(observation_);
        observation_ = 0;
    }
    const auto* source = static_cast<const uint8_t*>(input);
    while (bytes) {
        cache::Lease page;
        if (auto error = cache::acquire(*backing_, absolute / cache::page_size, page, owner_))
            return error;
        auto* data = page.writable();
        if (!data)
            return -TU_EROFS;
        const size_t within = absolute % cache::page_size;
        const auto amount = bytes < cache::page_size - within ? bytes : cache::page_size - within;
        for (size_t i = 0; i < amount; ++i)
            data[within + i] = source[i];
        source += amount;
        absolute += amount;
        bytes -= amount;
    }
    return 0;
}

long WritableView::flush() {
    return backing_ ? cache::flush(*backing_, owner_) : -TU_EINVAL;
}

long WritableView::close() {
    if (!backing_)
        return 0;
    if (auto error = flush()) {
        block::observation::failed(observation_);
        return error;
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
