#include <kernel/tuning.hpp>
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
    {"vm.file_cache_pages", "pages", 32, 1984, 1024, 1024},
    {"vm.readahead_pages", "pages", 0, 16, 16, 16},
    {"vm.writeback_pages", "pages", 1, 128, 128, 128},
    {"vm.dirty_percent", "percent", 25, 75, 50, 50},
    {"kern.sched.protect_ns", "ns", 0, 1000000000, TUNIX_SCHED_PROTECT_NS, TUNIX_SCHED_PROTECT_NS},
    {"vm.ext2_peak_publishers", "operations", 0, UINT32_MAX, 0, 0, false},
    {"fs.ext2.reclaim_blocks", "blocks", 1, 4096, 4096, 4096},
    {"fs.ext2.reservation_blocks", "blocks", 0, 256, 64, 64},
    {"vm.dirty_age_ms", "ms", 0, 60000, 100, 100},
    {"vm.read_inflight", "requests", 1, 4, 4, 4},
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
    return __atomic_load_n(&settings[key].value, __ATOMIC_RELAXED);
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
        ~Unlock() {
            gate.unlock();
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
    return 0;
}
}
