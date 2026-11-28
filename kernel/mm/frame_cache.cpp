#include <kernel/frame_cache.hpp>
#include <kernel/boot_cpu_array.hpp>
#include <kernel/memory.hpp>
#include <kernel/memory_lock.hpp>
#include <kernel/debug.hpp>

namespace kernel::memory {
namespace {

// Cached frames remain allocated in the global bitmap. Remote drainers
// can recover them under the cache lock without running an RPC on the owner.
struct alignas(64) Cache {
    SpinLock lock;
    uint64_t frames[32]{};
    size_t count = 0;
};

BootCpuArray<Cache> caches;
}

bool prepare_frame_caches(size_t aps) {
    return caches.prepare(aps);
}

// Use a CPU-local cache hit first; refill in a batch outside the cache lock
// so no cache lock is held while touching the physical allocator.
uint64_t allocate_frame() {
    if (!allocation_context())
        return 0;

    MemoryPin pin;
    auto& cache = caches[x86::current_cpu().id.value];
    {
        LockedIrq guard(cache.lock);
        if (cache.count)
            return cache.frames[--cache.count];
    }

    uint64_t frames[16];
    auto count = pages.allocate_batch(frames, 16);
    if (!count) {
        drain_frame_caches();
        count = pages.allocate_batch(frames, 16);
    }
    if (!count)
        return 0;

    const auto result = frames[--count];
    {
        LockedIrq guard(cache.lock);
        // Only this pinned CPU refills its cache; remote drainers only remove.
        for (size_t i = 0; i < count; ++i)
            cache.frames[cache.count++] = frames[i];
    }
    return result;
}

// Keep the cache bounded by returning half of a full cache to its shards.
// The detached excess is privately owned until release_batch completes.
void release_frame(uint64_t frame) {
    if (!frame || !allocation_context())
        debug::panic("mm", "invalid frame-cache release");

    MemoryPin pin;
    auto& cache = caches[x86::current_cpu().id.value];
    uint64_t excess[16];
    size_t count = 0;
    {
        LockedIrq guard(cache.lock);
        if (cache.count == 32)
            for (; count < 16; ++count)
                excess[count] = cache.frames[--cache.count];
        cache.frames[cache.count++] = frame;
    }
    if (count && !pages.release_batch(excess, count))
        debug::panic("mm", "invalid cached frames");
}

// Detach each cache under its lock and release its frames afterward.
// Other CPUs may refill or drain different caches concurrently.
size_t drain_frame_caches() {
    if (!allocation_context())
        return 0;
    size_t total = 0;
    for (unsigned i = 0, online = smp::online_count(); i < online; ++i) {
        auto& cache = caches[i];
        uint64_t frames[32];
        size_t count;
        {
            LockedIrq guard(cache.lock);
            count = cache.count;
            cache.count = 0;
            for (size_t i = 0; i < count; ++i)
                frames[i] = cache.frames[i];
        }
        if (count && !pages.release_batch(frames, count))
            debug::panic("mm", "frame-cache drain failed");
        total += count;
    }
    return total;
}

size_t cached_frames() {
    size_t total = 0;
    for (unsigned i = 0, online = smp::online_count(); i < online; ++i) {
        auto& cache = caches[i];
        LockedIrq guard(cache.lock);
        total += cache.count;
    }
    return total;
}
}
