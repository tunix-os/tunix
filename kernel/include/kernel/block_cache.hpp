#pragma once
#include <kernel/file_cache.hpp>
#include <kernel/block_device.hpp>

namespace kernel::cache {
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
