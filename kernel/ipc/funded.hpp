// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/heap.hpp>
#include <kernel/workload_resources.hpp>
#include <new>

namespace kernel::ipc::funded {
constexpr unsigned flags = user::workload::wired | user::workload::ipc;

// Messages, queue metadata and transport objects can be freed by a peer
// long after sender exit. Preserve both the original owner and exact cost
// in the same allocation. File descriptions keep the VFS allocator.
struct Header {
    user::workload::Controller* payer;
    size_t bytes, offset;
};

inline void* allocate_for(user::workload::Controller* payer, size_t bytes, size_t alignment,
                          size_t backing = 0) {
    if (!alignment || alignment > 4096 || (alignment & (alignment - 1)))
        return nullptr;
    if (alignment < alignof(Header))
        alignment = alignof(Header);
    const size_t offset = (sizeof(Header) + alignment - 1) & ~(alignment - 1);
    if (bytes > SIZE_MAX - offset || backing > SIZE_MAX - offset - bytes)
        return nullptr;
    auto cost = offset + bytes + backing;
    if (!user::workload::reserve_memory(payer, cost, flags))
        return nullptr;
    auto* raw = static_cast<unsigned char*>(memory::allocate(offset + bytes, alignment));
    if (!raw) {
        user::workload::release_memory(payer, cost, flags);
        return nullptr;
    }
    auto* data = raw + offset;
    new (data - sizeof(Header)) Header{payer, cost, offset};
    return data;
}

inline void* allocate(size_t bytes, size_t alignment, size_t backing = 0) {
    return allocate_for(user::workload::current_controller(), bytes, alignment, backing);
}

inline bool deallocate(void* pointer) {
    if (!pointer)
        return true;
    auto* data = static_cast<unsigned char*>(pointer);
    const auto header = *reinterpret_cast<const Header*>(data - sizeof(Header));
    const bool released = memory::deallocate(data - header.offset);
    if (released)
        user::workload::release_memory(header.payer, header.bytes, flags);
    return released;
}
}
