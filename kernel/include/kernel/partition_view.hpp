#pragma once
#include <kernel/partition.hpp>
#include <kernel/block_cache.hpp>

namespace kernel::file_pages { struct Domain; struct Source; }
namespace kernel::partition {
// Kernel-only read access, not a mounted filesystem or a device grant. Copies of
// slices share the physical disk's cache identity; no partition-relative aliases.
// Each view owns a cache freeze; the first owner excludes raw block mutations,
// refuses dirty/pinned/failed state, and invalidates clean pre-admission pages.
// The physical-medium gate remains held until the last view/slice is closed.
class ReadOnlyView {
public:
    ReadOnlyView() = default;
    ~ReadOnlyView();
    ReadOnlyView(const ReadOnlyView&) = delete;
    ReadOnlyView& operator=(const ReadOnlyView&) = delete;
    long open_disk(const block::Device&);
    Error discover(Workspace&, Catalog&);
    long slice(const Entry&, ReadOnlyView& output) const;
    long read(uint64_t byte_offset, void*, size_t) const;
    Reader reader() const;
    void reset();

private:
    friend struct file_pages::Domain;
    cache::Object* backing_ = nullptr;
    Extent extent_{};
    uint32_t sector_bytes_ = 0;
    const block::Device* device_ = nullptr;
    uint64_t observation_ = 0;
};

// One externally serialized writer owns the entire physical medium. Discover
// partitions through reader() before selecting an extent; no upgrade gap exists.
// Close flushes and drops the owner only on success. Failed destruction poisons
// and retains the cache/media owner permanently, never authorizing reuse.
class WritableView {
public:
    WritableView() = default;
    ~WritableView();
    WritableView(const WritableView&) = delete;
    WritableView& operator=(const WritableView&) = delete;
    long open_disk(const block::Device&);
    // Discover while exclusive admission is held, publishing copied metadata.
    Error discover(Workspace&, Catalog&);
    long select(const Entry&);
    uint64_t describe_filesystem(unsigned type, uint64_t mount_device);
    long read(uint64_t, void*, size_t) const;
    /** Publish coherent bytes. Buffered metadata backends pass a stable inode
     * owner under its publication exclusion; nullptr requests full-domain sync.
     * The owner's physical dependency proof outlives writeback/reclaim. */
    long write(uint64_t, const void*, size_t, file_pages::Source* dependency_owner = nullptr);
    long begin_edit(unsigned pages);
    void end_edit();
    long flush();
    file_pages::Domain* files = nullptr; ///< Trusted inode-owner routing, installed once.
    long close();
    Reader reader() const;
    void poison(long);

private:
    friend struct file_pages::Domain;
    cache::Object* backing_ = nullptr;
    Extent extent_{};
    uint32_t sector_bytes_ = 0;
    uint64_t owner_ = 0;
    bool selected_ = false;
    const block::Device* device_ = nullptr;
    uint64_t observation_ = 0, selected_observation_ = 0;
};

void self_test();
}
