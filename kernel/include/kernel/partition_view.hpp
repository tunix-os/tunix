#pragma once
#include <kernel/partition.hpp>
#include <kernel/block_cache.hpp>

namespace kernel::partition {
// Kernel-only read access, not a mounted filesystem or a device grant. Copies of
// slices share the physical disk's cache identity; no partition-relative aliases.
// Freeze external writes/table changes while discovering and using these views.
class ReadOnlyView {
public:
    ReadOnlyView() = default;
    ~ReadOnlyView();
    ReadOnlyView(const ReadOnlyView&) = delete;
    ReadOnlyView& operator=(const ReadOnlyView&) = delete;
    long open_disk(const block::Device&);
    long slice(const Entry&, ReadOnlyView& output) const;
    long read(uint64_t byte_offset, void*, size_t) const;
    Reader reader() const;
    void reset();

private:
    cache::Object* backing_ = nullptr;
    Extent extent_{};
    uint32_t sector_bytes_ = 0;
};

void self_test();
}
