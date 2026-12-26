// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors
#pragma once
#include <kernel/heap.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/vfs.hpp>
#include <new>

namespace kernel::vfs::snapshots {
/// Immutable data owned by an open file description. Neither a service
/// reply nor process enumeration keeps live object pointers past open.
struct Snapshot {
    task_resource::Ticket charge, payload_charge;
    size_t bytes = 0;
    uint8_t* data = nullptr;
};

inline bool charge_metadata(task_resource::Ticket& charge, size_t bytes) {
    return task_resource::reserve(charge, task_resource::Kind::metadata,
                                  task_resource::Origin::user, bytes) == task_resource::Error::none;
}

inline Snapshot* begin(File& file) {
    task_resource::Ticket charge;
    if (!charge_metadata(charge, sizeof(Snapshot)))
        return nullptr;
    auto* storage = memory::allocate(sizeof(Snapshot), alignof(Snapshot));
    if (!storage)
        return nullptr;
    auto* snapshot = new (storage) Snapshot;
    snapshot->charge = static_cast<task_resource::Ticket&&>(charge);
    file.context = snapshot;
    return snapshot;
}

// Callers request space outside topology, provider, task and descriptor
// locks. A retry discards any incomplete snapshot before collecting again.
inline bool allocate(Snapshot& snapshot, size_t bytes) {
    // Nothing has been published. Release the previous attempt before
    // reserving a larger one, including its non-overwritable charge.
    if (snapshot.data) {
        auto previous = static_cast<task_resource::Ticket&&>(snapshot.payload_charge);
        memory::deallocate(snapshot.data);
        snapshot.data = nullptr;
        snapshot.bytes = 0;
    }
    task_resource::Ticket charge;
    if (!charge_metadata(charge, bytes))
        return false;
    auto* data = static_cast<uint8_t*>(memory::allocate(bytes, alignof(uint64_t)));
    if (!data)
        return false;
    snapshot.payload_charge = static_cast<task_resource::Ticket&&>(charge);
    snapshot.data = data;
    snapshot.bytes = 0;
    return true;
}

inline long read_at(File& file, Transfer& transfer, size_t bytes, uint64_t offset) {
    const auto& snapshot = *static_cast<const Snapshot*>(file.context);
    const auto n = offset >= snapshot.bytes          ? 0
                   : bytes < snapshot.bytes - offset ? bytes
                                                     : snapshot.bytes - offset;
    return !n || transfer.out(transfer.context, 0, snapshot.data + offset, n) ? long(n)
                                                                              : -TU_EFAULT;
}

inline long read(File& file, Transfer& transfer, size_t bytes) {
    int64_t position;
    if (!position_begin(file, position))
        return -TU_EINTR;
    const auto result = read_at(file, transfer, bytes, uint64_t(position));
    position_end(file, result > 0 ? position + result : position);
    return result;
}

inline void close(File& file) {
    if (!file.context)
        return;
    auto* snapshot = static_cast<Snapshot*>(file.context);
    memory::deallocate(snapshot->data);
    snapshot->~Snapshot();
    memory::deallocate(snapshot);
}

constexpr Operations files(decltype(Operations::open_unlocked) prepare) {
    Operations result{read, nullptr, nullptr, close};
    result.stat = [](File& file, tunix_stat& output) {
        stat(*file.node, output);
        output.st_size = static_cast<Snapshot*>(file.context)->bytes;
    };
    result.read_at = read_at;
    result.open_unlocked = prepare;
    return result;
}
} // namespace kernel::vfs::snapshots
