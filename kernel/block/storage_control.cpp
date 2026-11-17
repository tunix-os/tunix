#include <kernel/storage_control.hpp>
#include <kernel/block_device.hpp>
#include <kernel/wait.hpp>

namespace kernel::storage {
namespace {
thread::Mutex gates[block::max_devices];
uint64_t generations[block::max_devices]{};

unsigned index(const block::Device& device) {
    for (unsigned i = 0; i < block::device_count(); ++i)
        if (block::device(i) == &device)
            return i;
    return block::max_devices;
}
}

uint64_t revision(const block::Device& device) {
    const auto i = index(device);
    if (i == block::max_devices)
        return 0;
    const auto value = __atomic_load_n(&generations[i], __ATOMIC_ACQUIRE);
    return value ? value : 1;
}

Administration::Administration(const block::Device& device) : index_(index(device)) {
    held = index_ < block::max_devices && gates[index_].lock();
}

Administration::~Administration() {
    if (held)
        gates[index_].unlock();
}

bool Administration::advance() {
    if (!held)
        return false;
    auto value = __atomic_load_n(&generations[index_], __ATOMIC_RELAXED);
    if (value == UINT64_MAX)
        return false;
    __atomic_store_n(&generations[index_], value ? value + 1 : 2, __ATOMIC_RELEASE);
    return true;
}
}
