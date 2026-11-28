#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::memory {
// Internal single-frame ownership layer. Cached frames remain allocated in the
// physical bitmap. Transfer a live frame exactly once; contents are unspecified.
bool prepare_frame_caches(size_t aps); // BSP before AP startup, with its own cache already usable.
uint64_t allocate_frame();
void release_frame(uint64_t frame);
// Safe from any process/boot CPU; no RPC and no allocator lock held on entry.
size_t drain_frame_caches();
size_t cached_frames();
}
