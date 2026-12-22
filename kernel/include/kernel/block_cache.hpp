// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/file_cache.hpp>
#include <kernel/block_device.hpp>
#include <kernel/block_range.hpp>

namespace kernel::cache {
/** Explicit read-flight owner. start submits without waiting or touching output
 * spans; finish copies only after the caller revalidates/locks those destinations.
 * Backing remains pinned through every accepted ticket's retirement. Methods are
 * externally serialized in sleepable context; no backend mutex remains held
 * between calls. The span array and destination addresses stay valid until
 * active() is false. Destruction requires an inactive owner.
 * @see @ref md_docs_2vm-cache "Persistent cache windows"
 */
class DeviceRead {
public:
    DeviceRead() = default;
    DeviceRead(const DeviceRead&) = delete;
    DeviceRead& operator=(const DeviceRead&) = delete;
    ~DeviceRead();
    /** Start under the physical backing's media admission. Even a failed start
     * can leave active work: drain it before releasing spans or retrying reads. */
    long start(Object&, const block::ReadSpan*, unsigned count, unsigned depth, uint64_t owner);
    /// Drain; discard suppresses destination copies, not accepted device requests.
    long finish(bool discard = false);
    /** Zero can mean still active. Check active() after every call. Without
     * discard, hold destination contents locks and revalidate layout first.
     * wait=false avoids waiting for normal I/O, but mutex admission and error
     * retirement can still sleep; this is not an IRQ-safe polling API. */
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

/** Immutable write-flight owner. Tickets may retain the sealed kernel image;
 * unsubmitted spans retain their operation snapshot until definitive retirement.
 * Foreground drain may borrow progress credits, background admission cannot.
 * Retain the span array, immutable source bytes and layout admission until
 * active() is false; destruction is not implicit synchronization. Methods are
 * externally serialized in sleepable context.
 * @see DeviceRead
 * @see @ref md_docs_2vm-cache "Writeback versions and lifetime"
 */
class DeviceWrite {
public:
    DeviceWrite() = default;
    DeviceWrite(const DeviceWrite&) = delete;
    DeviceWrite& operator=(const DeviceWrite&) = delete;
    ~DeviceWrite();
    /// Exact writable media-owner token required. A failed start may still be active.
    long start(Object&, const block::WriteSpan*, unsigned count, unsigned depth, uint64_t owner,
               block::WriteSnapshot&);
    /** Collect/refill; wait=true also permits reserved progress and drains.
     * Zero is not a completion predicate: check active(). Error retirement and
     * mutex admission can sleep even when wait=false. Never replay accepted I/O. */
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
/** Make one isolated, complete metadata page durable under the exclusive
 * media epoch. The caller holds layout exclusion, retains immutable data
 * through completion and has fenced all dependencies. ENOTSUP is a clean
 * refusal before submission. Never retry any other error. */
long device_durable_page(Object&, uint64_t byte_offset, const void* data, uint64_t owner);
/** Submit a bounded write plan and retire accepted requests. For a single
 * final data range before a fence the adapter may request FUA. The caller
 * still requests the fence, even on success. */
long device_write_ranges(Object&, const block::WriteSpan*, unsigned count, unsigned depth,
                         uint64_t owner, bool final_data = false);
/// Parallel fills target slices of one private contiguous allocation. They
/// use ordinary queue slots. A refusal re-enters the serialized demand path
/// where the reader can borrow prepaid progress slots. Bulk and progress
/// reads can span unrelated frames and must never infer virtual contiguity.
enum class ReadAdmission { bulk, parallel, progress };

/// Direct canonical destinations; no physical-cache page is created by these reads.
long device_read_ranges(Object&, const block::ReadSpan*, unsigned count, unsigned depth,
                        uint64_t owner, ReadAdmission, block::ReadDestination = {});
}
