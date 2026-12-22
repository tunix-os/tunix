// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/scratch.hpp>
#include <stdint.h>

namespace kernel::vfs {
/** Operation-owned transfer buffer over reusable private kernel scratch.
 * Reads/writes carry up to 64 KiB without enlarging kernel stacks. Allocation
 * failure falls back to one stack page. Contents are unspecified until filled;
 * only initialized transfer bytes may reach a backend or userspace. Returning
 * the borrow permits reuse; pressure later reclaims its idle mapping. */
class ReadBuffer {
public:
    static constexpr size_t capacity = 64 * 1024; ///< Transfer window, not a syscall size limit.

    explicit ReadBuffer(size_t requested) {
        if (requested > sizeof(small_)) {
            size_ = requested < capacity ? requested : capacity;
            allocated_ = memory::acquire_scratch((size_ + 4095) / 4096);
            if (!allocated_.base)
                size_ = sizeof(small_);
        }
    }

    ~ReadBuffer() {
        memory::release_scratch(allocated_);
    }

    ReadBuffer(const ReadBuffer&) = delete;
    ReadBuffer& operator=(const ReadBuffer&) = delete;

    uint8_t* data() {
        return allocated_.base ? static_cast<uint8_t*>(allocated_.base) : small_;
    }

    size_t size() const {
        return size_;
    }

private:
    uint8_t small_[4096];
    memory::ScratchAllocation allocated_;
    size_t size_ = sizeof(small_);
};
}
