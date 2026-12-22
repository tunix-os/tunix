// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/user_memory.hpp>
#include <tunix/abi.h>

namespace kernel::user {
/// VFS transfer context for a checked user range, including off-CPU copies.
struct Buffer {
    Space& space;
    uintptr_t address;

    static long resident(void* pointer, size_t offset, const vfs::ResidentIo& io) {
        auto& buffer = *static_cast<Buffer*>(pointer);
        if (offset > UINTPTR_MAX - buffer.address)
            return -TU_EAGAIN;
        return copy_resident(buffer.space, buffer.address + offset, io);
    }

    static bool out(void* pointer, size_t offset, const void* source, size_t bytes) {
        auto& buffer = *static_cast<Buffer*>(pointer);
        return offset <= UINTPTR_MAX - buffer.address &&
               copy_to(buffer.space, buffer.address + offset, source, bytes);
    }

    static bool in(void* pointer, size_t offset, void* destination, size_t bytes) {
        auto& buffer = *static_cast<Buffer*>(pointer);
        return offset <= UINTPTR_MAX - buffer.address &&
               copy_from(buffer.space, destination, buffer.address + offset, bytes);
    }
};
}
