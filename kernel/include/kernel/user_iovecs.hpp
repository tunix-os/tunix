// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/heap.hpp>
#include <kernel/user_memory.hpp>
#include <tunix/abi.h>

namespace kernel::user {
/** One stable copy of a syscall's iovec descriptors. Keep small requests inline
 * and allocate large vectors only for the duration of the backend operation. */
class IoVectors {
public:
    IoVectors() = default;
    IoVectors(const IoVectors&) = delete;
    IoVectors& operator=(const IoVectors&) = delete;

    ~IoVectors() {
        if (items_ != local_)
            memory::deallocate(items_);
    }

    long snapshot(Space& space, uintptr_t address, size_t count) {
        if (count > TU_IOV_MAX)
            return -TU_EINVAL;
        if (count > sizeof(local_) / sizeof(*local_)) {
            items_ = static_cast<tunix_iovec*>(memory::allocate(count * sizeof(*items_)));
            if (!items_)
                return -TU_ENOMEM;
        }
        return !count || copy_from(space, items_, address, count * sizeof(*items_)) ? 0
                                                                                    : -TU_EFAULT;
    }

    const tunix_iovec& operator[](size_t index) const {
        return items_[index];
    }

private:
    tunix_iovec local_[16];
    tunix_iovec* items_ = local_;
};
}
