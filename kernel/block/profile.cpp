// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/storage_profile.hpp>
#include <kernel/thread.hpp>
#include <kernel/irq_state.hpp>
#include <kernel/clock.hpp>
#include <kernel/smp.hpp>
#include <kernel/heap.hpp>
#include <kernel/virtual_memory.hpp>

namespace kernel::storage_profile {
Data data;
static_assert(sizeof(Data) == 88);

bool prepare() {
    if (data.rows)
        return true;
    const auto count = smp::online_count();
    auto* rows =
        static_cast<decltype(data.rows)>(memory::allocate_zeroed(count, sizeof(*data.rows), 64));
    if (!rows)
        return false;
    auto* queues = static_cast<decltype(data.queues)>(
        memory::allocate_zeroed(count, sizeof(*data.queues), 64));
    if (!queues) {
        memory::deallocate(rows);
        return false;
    }
    data.root = memory::kernel_root();
    data.cpu_count = count;
    data.queues = queues;
    data.rows = rows;
    return true;
}

namespace {
void record(Phase phase, unsigned bank, uint64_t bytes, uint64_t wall, uint64_t cpu,
            uint64_t exclusive_wall, uint64_t exclusive_cpu) {
    if (!bank || bank >= banks)
        return;
    x86::IrqGuard guard;
    auto& r = data.rows[x86::current_cpu().id.value][bank][unsigned(phase)];
    ++r.calls;
    r.bytes += bytes;
    r.wall_ns += wall;
    r.cpu_ns += cpu;
    r.exclusive_wall_ns += exclusive_wall;
    r.exclusive_cpu_ns += exclusive_cpu;
    if (wall > r.maximum_wall_ns)
        r.maximum_wall_ns = wall;
    if (cpu > r.maximum_cpu_ns)
        r.maximum_cpu_ns = cpu;
    unsigned bucket = 0;
    for (auto us = wall / 1000; us > 1 && bucket < 15; us >>= 1)
        ++bucket;
    ++r.histogram[bucket];
}
}

void submission(unsigned bank, unsigned queue, unsigned depth, uint64_t bytes) {
    if (!bank || bank >= banks || queue >= 4)
        return;
    x86::IrqGuard guard;
    auto& r = data.queues[x86::current_cpu().id.value][bank][queue];
    ++r.submissions;
    r.bytes += bytes;
    r.depth_sum += depth;
    if (depth > r.depth_peak)
        r.depth_peak = depth;
    ++r.depth_histogram[depth < 15 ? depth : 15];
}

unsigned bank() {
    return unsigned(tuning::get(tuning::storage_profile));
}

void event(Phase phase, unsigned bank, uint64_t bytes, uint64_t wall) {
    record(phase, bank, bytes, wall, 0, wall, 0);
}

void Scope::start(Phase phase, uint64_t bytes) {
    bank_ = bank();
    if (!bank_)
        return;
    if (!thread::profile_sample(wall_, cpu_, context_)) {
        __atomic_add_fetch(&data.invalid, uint64_t(1), __ATOMIC_RELAXED);
        bank_ = 0;
        return;
    }
    child_wall_ = child_cpu_ = 0;
    phase_ = phase;
    bytes_ = bytes;
    parent_ = static_cast<Scope*>(*context_);
    *context_ = this;
}

Scope::~Scope() {
    if (!bank_)
        return;
    uint64_t wall, cpu;
    void** context;
    if (!thread::profile_sample(wall, cpu, context) || context != context_ || *context_ != this ||
        wall < wall_ || cpu < cpu_) {
        __atomic_add_fetch(&data.invalid, uint64_t(1), __ATOMIC_RELAXED);
        *context_ = parent_;
        return;
    }
    *context_ = parent_;
    wall -= wall_;
    cpu -= cpu_;
    if (parent_) {
        parent_->child_wall_ += wall;
        parent_->child_cpu_ += cpu;
    }
    record(phase_, bank_, bytes_, wall, cpu, wall > child_wall_ ? wall - child_wall_ : 0,
           cpu > child_cpu_ ? cpu - child_cpu_ : 0);
}
}
