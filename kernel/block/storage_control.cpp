// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/storage_control.hpp>
#include <kernel/block_device.hpp>
#include <kernel/wait.hpp>
#include <kernel/stable_index.hpp>

namespace kernel::storage {
namespace {
struct State {
    thread::Mutex gate;
    uint64_t generation = 1;
};

constinit StableIndex<State> states;
}

uint64_t revision(const block::Device& device) {
    if (block::device(device.index) != &device)
        return 0;
    const auto* state = states.find(device.index);
    return state ? __atomic_load_n(&state->generation, __ATOMIC_ACQUIRE) : 1;
}

Administration::Administration(const block::Device& device) : index_(device.index) {
    if (block::device(index_) == &device)
        if (auto* state = states.prepare(index_))
            held = state->gate.lock();
}

Administration::~Administration() {
    if (held)
        states.find(index_)->gate.unlock();
}

bool Administration::advance() {
    if (!held)
        return false;
    auto value = __atomic_load_n(&states.find(index_)->generation, __ATOMIC_RELAXED);
    if (value == UINT64_MAX)
        return false;
    __atomic_store_n(&states.find(index_)->generation, value ? value + 1 : 2, __ATOMIC_RELEASE);
    return true;
}
}
