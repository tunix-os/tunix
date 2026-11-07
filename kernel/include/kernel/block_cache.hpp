#pragma once
#include <kernel/file_cache.hpp>
#include <kernel/block_device.hpp>
#include <kernel/block_range.hpp>

namespace kernel::cache {
/** Explicit read-flight owner. start submits without waiting or touching output
 * spans; finish copies only after the caller revalidates/locks those destinations.
 * Backing remains pinned through every accepted ticket's retirement. Methods are
 * externally serialized; no backend mutex remains held between calls. */
class DeviceRead {
public:
    DeviceRead() = default;
    DeviceRead(const DeviceRead&) = delete;
    DeviceRead& operator=(const DeviceRead&) = delete;
    ~DeviceRead();
    long start(Object&, const block::ReadSpan*, unsigned count, unsigned depth, uint64_t owner);
    long finish(bool discard = false);
    long advance(bool wait, bool discard = false);

    bool active() const {
        return object_ != nullptr;
    }

private:
    using Window = block::detail::RangeWindow<false, block::ReadSpan>;
    alignas(Window) unsigned char storage_[sizeof(Window)];
    Window* window_ = nullptr;
    Object* object_ = nullptr;
};

/** Immutable write-flight owner. submit snapshots into driver-owned staging;
 * unsubmitted spans retain their operation snapshot until definitive retirement.
 * Foreground drain may borrow progress credits, background admission cannot. */
class DeviceWrite {
public:
    DeviceWrite() = default;
    DeviceWrite(const DeviceWrite&) = delete;
    DeviceWrite& operator=(const DeviceWrite&) = delete;
    ~DeviceWrite();
    long start(Object&, const block::WriteSpan*, unsigned count, unsigned depth, uint64_t owner);
    long advance(bool wait);

    bool active() const {
        return object_ != nullptr;
    }

private:
    using Window = block::detail::RangeWindow<true, block::WriteSpan>;
    alignas(Window) unsigned char storage_[sizeof(Window)];
    Window* window_ = nullptr;
    Object* object_ = nullptr;
};

// Returns a counted reference to one boot-owned metadata-cache identity per
// registered device. Repeated calls share pages instead of creating aliases.
// The adapter accepts whole 4-KiB pages. ReadOnlyView slices translate to this
// parent identity, including when partition boundaries are not page aligned.
Object* block_object(const block::Device&);
/// Sector-aligned inode-owner I/O bypasses physical residency, under the same media epoch.
long device_io(Object&, uint64_t offset, void*, size_t bytes, bool write, uint64_t owner);
long device_flush(Object&, uint64_t owner);
/// Submit a bounded write plan concurrently, then drain all accepted requests.
long device_write_ranges(Object&, const block::WriteSpan*, unsigned count, unsigned depth,
                         uint64_t owner);
/// Direct canonical destinations; no physical-cache page is created by these reads.
long device_read_ranges(Object&, const block::ReadSpan*, unsigned count, unsigned depth,
                        uint64_t owner, bool demand = false);

}
