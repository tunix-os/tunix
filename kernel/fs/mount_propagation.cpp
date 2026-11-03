#include <kernel/mount_propagation.hpp>
#include <kernel/debug.hpp>
#include <tunix/abi.h>

namespace kernel::vfs {
const PropagationGraph::State* PropagationGraph::get(uint64_t id) const {
    if (!id)
        return nullptr;
    const auto& group = groups_[id & (capacity - 1)];
    return group.id == id ? &group : nullptr;
}

bool PropagationGraph::can_create(unsigned count) const {
    return count <= capacity - used_ && count <= (UINT64_MAX >> slot_bits) - incarnation_;
}

long PropagationGraph::create(bool shared, uint64_t master, uint64_t& result) {
    if (result || (master && !get(master)))
        return -TU_EINVAL;
    if (!can_create(1))
        return -TU_ENOSPC;
    while (groups_[hint_].id)
        hint_ = (hint_ + 1) & (capacity - 1);
    auto& group = groups_[hint_];
    group.id = (incarnation_++ << slot_bits) | hint_;
    group.master = master;
    group.shared = shared;
    group.references = 1;
    group.members = 0;
    if (master)
        ++groups_[master & (capacity - 1)].references;
    ++used_;
    result = group.id;
    return 0;
}

long PropagationGraph::join(uint64_t id) {
    const auto* found = get(id);
    if (!found)
        return -TU_ENOENT;
    if ((!found->shared && found->members) || found->members == capacity ||
        found->references == UINT32_MAX)
        return -TU_ENOSPC;
    auto& group = groups_[id & (capacity - 1)];
    ++group.references;
    ++group.members;
    return 0;
}

void PropagationGraph::release(uint64_t id) {
    while (id) {
        if (!get(id))
            debug::panic("mount-propagation", "stale group release");
        auto& group = groups_[id & (capacity - 1)];
        if (!group.references)
            debug::panic("mount-propagation", "reference underflow");
        if (--group.references)
            return;
        if (group.members)
            debug::panic("mount-propagation", "live members lost owner");
        const auto master = group.master;
        group = {};
        --used_;
        hint_ = unsigned(id & (capacity - 1));
        id = master; // Iterative master-chain reclamation, without kernel-stack growth.
    }
}

void PropagationGraph::leave(uint64_t id) {
    if (!get(id) || !groups_[id & (capacity - 1)].members)
        debug::panic("mount-propagation", "missing member");
    --groups_[id & (capacity - 1)].members;
    release(id);
}

bool PropagationGraph::receives(uint64_t destination, uint64_t origin) const {
    if (!origin || !get(origin))
        return false;
    for (unsigned depth = 0; destination && depth < capacity; ++depth) {
        const auto* group = get(destination);
        if (!group)
            return false;
        if (destination == origin)
            return true;
        destination = group->master;
    }
    return false;
}

long PropagationGraph::make_shared(uint64_t id) {
    if (!get(id))
        return -TU_ENOENT;
    groups_[id & (capacity - 1)].shared = true;
    return 0;
}
}
