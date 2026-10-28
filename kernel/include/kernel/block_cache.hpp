#pragma once
#include <kernel/file_cache.hpp>
#include <kernel/block_device.hpp>

namespace kernel::cache {
// Returns a counted reference to one boot-owned metadata-cache identity per
// registered device. Repeated calls share pages instead of creating aliases.
// The adapter accepts whole 4-KiB pages. ReadOnlyView slices translate to this
// parent identity, including when partition boundaries are not page aligned.
Object* block_object(const block::Device&);
}
