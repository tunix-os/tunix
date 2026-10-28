#include <kernel/partition_view.hpp>
#include <tunix/abi.h>

namespace kernel::partition {
ReadOnlyView::~ReadOnlyView() {
    reset();
}

void ReadOnlyView::reset() {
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
    return 0;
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
    cache::retain(*backing_);
    output.extent_ = {absolute, relative.bytes};
    output.sector_bytes_ = sector_bytes_;
    output.backing_ = backing_;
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
