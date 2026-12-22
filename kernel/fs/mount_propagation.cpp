// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/mount_propagation.hpp>
#include <kernel/debug.hpp>
#include <tunix/abi.h>

namespace kernel::vfs {
PropagationGraph::State* PropagationGraph::find(uint64_t id) const {
    auto* node = groups_.find(id);
    return node ? static_cast<State*>(node->object) : nullptr;
}

const PropagationGraph::State* PropagationGraph::get(uint64_t id) const {
    return find(id);
}

bool PropagationGraph::can_create(size_t count) const {
    return count <= UINT64_MAX - next_id_;
}

long PropagationGraph::create(State& group, bool shared, uint64_t master, uint64_t& result) {
    auto* upstream = master ? find(master) : nullptr;
    if (result || group.id || (master && !upstream))
        return -TU_EINVAL;
    if (!can_create(1) || (upstream && upstream->references == SIZE_MAX))
        return -TU_ENOSPC;
    group.id = next_id_++;
    group.master = master;
    group.shared = shared;
    group.references = 1;
    group.upstream_ = upstream;
    if (upstream)
        ++upstream->references;
    if (!groups_.insert(group.lookup_, group.id, &group))
        debug::panic("mount-propagation", "duplicate group identity");
    result = group.id;
    return 0;
}

long PropagationGraph::join(uint64_t id) {
    auto* group = find(id);
    if (!group)
        return -TU_ENOENT;
    if ((!group->shared && group->members) || group->references == SIZE_MAX)
        return -TU_ENOSPC;
    ++group->references;
    ++group->members;
    return 0;
}

void PropagationGraph::release(uint64_t id) {
    if (!id)
        return;
    auto* group = find(id);
    if (!group)
        debug::panic("mount-propagation", "stale group release");
    // Master references keep the entire chain valid. Withdraw dead records
    // iteratively and defer deallocation until publication locks are gone.
    while (group) {
        if (!group->references)
            debug::panic("mount-propagation", "reference underflow");
        if (--group->references)
            return;
        if (group->members || !groups_.remove(group->lookup_))
            debug::panic("mount-propagation", "invalid group retirement");
        group->retired_next = retired_;
        retired_ = group;
        group = group->upstream_;
    }
}

void PropagationGraph::leave(uint64_t id) {
    auto* group = find(id);
    if (!group || !group->members)
        debug::panic("mount-propagation", "missing member");
    --group->members;
    release(id);
}

bool PropagationGraph::receives(uint64_t destination, uint64_t origin) const {
    if (!origin)
        return false;
    // Every edge points to an older identity. Master IDs never recycle.
    for (auto* group = find(destination); group && group->id >= origin; group = group->upstream_)
        if (group->id == origin)
            return true;
    return false;
}

long PropagationGraph::make_shared(uint64_t id) {
    auto* group = find(id);
    if (!group)
        return -TU_ENOENT;
    group->shared = true;
    return 0;
}

PropagationGraph::State* PropagationGraph::take_retired() {
    auto* result = retired_;
    retired_ = nullptr;
    return result;
}
}
