#pragma once
#include <kernel/file_cache.hpp>
#include <kernel/block_device.hpp>

namespace kernel::cache {
// Returns a counted reference to one boot-owned metadata-cache identity per
// registered device. Repeated calls share pages instead of creating aliases.
// The initial adapter accepts whole 4-KiB pages; partition views come next.
Object* block_object(const block::Device&);
}
