#include <kernel/tuning.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/clock.hpp>
#include <kernel/scratch.hpp>
#include <kernel/file_cache.hpp>
#include <kernel/wait.hpp>
#include <kernel/debug.hpp>
#include <tunix/abi.h>

namespace kernel::tuning {
namespace {
struct Setting {
    const char* name;
    const char* unit;
    uint64_t minimum, maximum, initial, value;
    bool writable = true;
};

Setting settings[count] = {
    {"vm.file_cache_pages", "pages", 32, 32704, 4096, 4096},
    {"vm.readahead_pages", "pages", 0, 64, 64, 64},
    {"vm.writeback_pages", "pages", 1, 128, 128, 128},
    {"vm.dirty_percent", "percent", 25, 75, 50, 50},
    {"kern.sched.protect_ns", "ns", 0, 1000000000, TUNIX_SCHED_PROTECT_NS, TUNIX_SCHED_PROTECT_NS},
    {"vm.ext2_peak_publishers", "operations", 0, UINT32_MAX, 0, 0, false},
    {"fs.ext2.reclaim_blocks", "blocks", 1, 4096, 4096, 4096},
    {"fs.ext2.reservation_blocks", "blocks", 0, 256, 64, 64},
    {"vm.dirty_age_ms", "ms", 0, 60000, 100, 100},
    {"vm.read_inflight", "requests", 1, 4, 4, 4},
    {"vm.cache_max_pages", "pages", 128, 32768, 8192, 8192},
    {"vm.cache_free_pages", "pages", 128, 65536, 4096, 4096},
    {"vm.cache_refaults", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.cache_evictions", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.cache_shard_hits", "hits", 0, UINT64_MAX, 0, 0, false},
    {"vm.cache_descriptors", "slots", 0, 32768, 128, 128, false},
    {"vm.inode_cache_entries", "entries", 32, 960, 512, 512},
    {"vm.dentry_cache_entries", "entries", 64, 4032, 2048, 2048},
    {"vm.metadata_reclaimed", "objects", 0, UINT64_MAX, 0, 0, false},
    {"vm.parallel_reads", "bool", 0, 1, 1, 1},
    {"vm.domain_profile", "bool", 0, 1, 0, 0},
    {"vm.domain_wait_ns", "ns", 0, UINT64_MAX, 0, 0, false},
    {"vm.domain_read_peak", "readers", 0, UINT32_MAX, 0, 0, false},
    {"vm.write_inflight", "requests", 1, 4, 4, 4},
    {"vm.dirty_background_percent", "percent", 1, 74, 25, 25},
    {"vm.dirty_device_pages", "pages", 128, 32768, 32768, 32768},
    {"vm.dirty_pause_us", "us", 0, 10000, 100, 100},
    {"vm.storage_profile", "bank", 0, 8, 0, 0},
    {"vm.scratch_pages", "pages", 0, 16384, 2048, 2048},
    {"vm.scratch_hits", "borrows", 0, UINT64_MAX, 0, 0, false},
    {"vm.scratch_misses", "borrows", 0, UINT64_MAX, 0, 0, false},
    {"vm.scratch_backing", "pages", 0, 16384, 0, 0, false},
    {"vm.range_mapping", "bool", 0, 1, 1, 1},
    {"vm.page_batch_pages", "pages", 1, 64, 32, 32},
    {"vm.read_ahead_windows", "windows", 0, 4, 4, 4},
    {"vm.write_ahead_windows", "windows", 0, 2, 2, 2},
    {"vm.read_zero_full", "bool", 0, 1, 0, 0},
    {"vm.io_completion_pages", "pages", 1, 64, 32, 32},
    {"kern.fast_clock", "bool", 0, 1, 1, 1},
    {"vm.image_maps", "maps", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_shared_faults", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_private_faults", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_cow_faults", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_reclaim_ptes", "PTEs", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_refaults", "PTEs", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_second_chances", "PTEs", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_reclaim_scans", "PTEs", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_fault_retries", "faults", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_reclaim", "bool", 0, 1, 1, 1},
    {"vm.image_reclaim_age", "bool", 0, 1, 1, 1},
    {"vm.reclaim_pages", "pages", 0, cache::maximum_capacity, 0, 0},
};
unsigned ext2_publishers = 0;
thread::Mutex gate;
uint64_t generation = 1;

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

void text(char* destination, const char* source) {
    while ((*destination++ = *source++)) {
    }
}
}

uint64_t get(Key key) {
    if (key >= image_maps && key <= image_fault_retries)
        return user::image_metric(key - image_maps);
    if (key >= scratch_hits && key <= scratch_backing)
        return memory::scratch_metric(key - scratch_hits);
    if (key >= cache_refaults && key <= cache_descriptors)
        return cache::metric(key - cache_refaults);
    return __atomic_load_n(&settings[key].value, __ATOMIC_RELAXED);
}

void domain_wait(uint64_t ns) {
    __atomic_add_fetch(&settings[domain_wait_ns].value, ns, __ATOMIC_RELAXED);
}

void domain_reader(unsigned active) {
    auto& peak = settings[domain_read_peak].value;
    auto old = __atomic_load_n(&peak, __ATOMIC_RELAXED);
    while (old < active && !__atomic_compare_exchange_n(&peak, &old, uint64_t(active), false,
                                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

void reclaimed_metadata() {
    __atomic_add_fetch(&settings[metadata_reclaimed].value, uint64_t(1), __ATOMIC_RELAXED);
}

void ext2_publication(bool begin) {
    if (!begin) {
        if (!__atomic_fetch_sub(&ext2_publishers, 1u, __ATOMIC_ACQ_REL))
            debug::panic("ext2", "publication observation underflow");
        return;
    }
    const auto active = __atomic_add_fetch(&ext2_publishers, 1u, __ATOMIC_ACQ_REL);
    auto& peak = settings[ext2_peak_publishers].value;
    auto old = __atomic_load_n(&peak, __ATOMIC_RELAXED);
    while (old < active && !__atomic_compare_exchange_n(&peak, &old, uint64_t(active), false,
                                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

long control(tunix_sysctl_request& request) {
    if (request.version != TUNIX_SYSCTL_VERSION || request.bytes != sizeof(request) ||
        request.reserved[0] || request.reserved[1] || request.flags ||
        request.operation < TU_SYSCTL_READ || request.operation > TU_SYSCTL_NEXT)
        return -TU_EINVAL;
    bool terminated = false;
    for (auto c : request.name)
        if (!c) {
            terminated = true;
            break;
        }
    if (!terminated)
        return -TU_EINVAL;
    unsigned index = count;
    if (request.operation == TU_SYSCTL_NEXT) {
        if (request.cursor >= count)
            return -TU_ENOENT;
        index = unsigned(request.cursor);
    } else {
        if (request.cursor)
            return -TU_EINVAL;
        for (unsigned i = 0; i < count; ++i)
            if (equal(request.name, settings[i].name)) {
                index = i;
                break;
            }
    }
    if (index == count)
        return -TU_ENOENT;
    if (!gate.lock())
        return -TU_EINTR;

    struct Unlock {
        bool held = true;

        void release() {
            if (held)
                gate.unlock();
            held = false;
        }

        ~Unlock() {
            release();
        }
    } unlock;

    auto& setting = settings[index];
    const auto operation = request.operation;
    if (operation == TU_SYSCTL_WRITE) {
        if (!setting.writable)
            return -TU_EPERM;
        if (request.generation && request.generation != generation)
            return -TU_EAGAIN;
        if (request.value < setting.minimum || request.value > setting.maximum)
            return -TU_ERANGE;
        if (generation == UINT64_MAX)
            return -TU_EOVERFLOW;
        __atomic_store_n(&setting.value, request.value, __ATOMIC_RELEASE);
        if (index == fast_clock)
            clock::configure_userspace(request.value != 0);
        ++generation;
    }
    request = {};
    request.version = TUNIX_SYSCTL_VERSION;
    request.bytes = sizeof(request);
    request.operation = operation;
    request.flags = TU_SYSCTL_GLOBAL | (setting.writable ? TU_SYSCTL_WRITABLE : 0);
    request.cursor = operation == TU_SYSCTL_NEXT ? index + 1 : 0;
    request.generation = generation;
    request.value = get(Key(index));
    request.minimum = setting.minimum;
    request.maximum = setting.maximum;
    request.initial = setting.initial;
    text(request.name, setting.name);
    text(request.unit, setting.unit);
    if (operation == TU_SYSCTL_WRITE && index == reclaim_pages) {
        const auto maximum = size_t(request.value);
        // Publication/readback describes admission, not promised progress.
        // Cache/backend work must not block unrelated control/statistic reads.
        unlock.release();
        (void)cache::reclaim(maximum, false);
    }
    return 0;
}
}
