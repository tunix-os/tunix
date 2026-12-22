// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/mounted_partition.hpp>
#include <kernel/partition.hpp>
#include <kernel/block_cache.hpp>

namespace kernel::file_pages {
struct Domain;
struct Source;
}

namespace kernel::partition {
struct VolumeLease;

inline GeometryPolicy volume_geometry(const block::Device& device) {
#if TUNIX_ROOT_DISK && TUNIX_ROOT_USB
    // A removable root image can occupy a prefix of the destination stick.
    // The parser still validates both copies within that declared prefix.
    if (device.metadata.transport == block::Transport::usb)
        return GeometryPolicy::raw_image;
#else
    (void)device;
#endif
    return GeometryPolicy::whole_disk;
}

// Kernel-only read access, not a mounted filesystem or a device grant. Copies of
// slices share the physical disk's cache identity; no partition-relative aliases.
// Whole-disk views freeze the medium. Partition views instead share one epoch
// with nonoverlapping writable volumes; derived slices retain their volume lease.
class ReadOnlyView {
public:
    ReadOnlyView() = default;
    ~ReadOnlyView();
    ReadOnlyView(const ReadOnlyView&) = delete;
    ReadOnlyView& operator=(const ReadOnlyView&) = delete;
    long open_disk(const block::Device&);
    /// Shared-medium lease for one validated partition; no whole-disk freeze.
    long open_partition(const block::Device&, unsigned number);
    Error discover(Workspace&, Catalog&);
    long slice(const Entry&, ReadOnlyView& output) const;
    long read(uint64_t byte_offset, void*, size_t) const;
    Reader reader() const;
    void reset();
    block::MountedPartition describe_filesystem(unsigned type, uint64_t mount_device);

private:
    friend struct file_pages::Domain;
    cache::Object* backing_ = nullptr;
    Extent extent_{};
    uint32_t sector_bytes_ = 0;
    const block::Device* device_ = nullptr;
    uint64_t observation_ = 0, owner_ = 0, selected_observation_ = 0;
    VolumeLease* volume_ = nullptr;
};

// An externally serialized writer owns a checked extent. open_disk retains the
// legacy exclusive-medium contract; open_partition shares a medium session with
// other disjoint volumes. Raw and selected claims never overlap.
// Close flushes and drops the owner only on success. Failed destruction poisons
// and retains the cache/media owner permanently, never authorizing reuse.
class WritableView {
public:
    WritableView() = default;
    ~WritableView();
    WritableView(const WritableView&) = delete;
    WritableView& operator=(const WritableView&) = delete;
    long open_disk(const block::Device&);
    /// Shared-medium lease for one validated partition; no whole-disk freeze.
    long open_partition(const block::Device&, unsigned number);
    // Discover while exclusive admission is held, publishing copied metadata.
    Error discover(Workspace&, Catalog&);
    long select(const Entry&);
    block::MountedPartition describe_filesystem(unsigned type, uint64_t mount_device);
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
    VolumeLease* volume_ = nullptr;
    const block::Device* device_ = nullptr;
    uint64_t observation_ = 0, selected_observation_ = 0;
};

void self_test();
}
