// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <errno.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <tunix/render.h>
#include <unistd.h>

namespace tunix::display::virtio {
/** One driver reservation for private render resources and state. The
 * render registry lock serializes demand and retirement. Amounts belong to
 * the object through its last confirmed hardware use, including tentative
 * state edits until the batch outcome is known. */
class RenderBudget {
public:
    RenderBudget() = default;
    RenderBudget(const RenderBudget&) = delete;
    RenderBudget& operator=(const RenderBudget&) = delete;

    int acquire(uint64_t bytes) {
        uint64_t need;
        if (!bytes || __builtin_add_overflow(used_, bytes, &need))
            return EOVERFLOW;
        if (need > capacity_) {
            uint64_t target;
            if (__builtin_add_overflow(capacity_, capacity_ / 2, &target) || target < need)
                target = need;
            int error = resize(target);
            // Optional headroom may fail when scanout or another context
            // holds most of the existing provider budget.
            if (error == ENOMEM && target != need)
                error = resize(need);
            if (error)
                return error;
        }
        used_ = need;
        return 0;
    }

    void release(uint64_t bytes) {
        if (bytes > used_)
            _exit(1);
        used_ -= bytes;
        if (!used_) {
            close(fd_);
            fd_ = -1;
            capacity_ = 0;
        } else if (used_ <= capacity_ / 2) {
            // A failed shrink retains the original accountable reservation.
            resize(used_);
        }
    }

private:
    int resize(uint64_t bytes) {
        if (fd_ < 0) {
            const int fd = ioctl(0, TU_RENDER_RESERVE, &bytes);
            if (fd < 0)
                return errno;
            fd_ = fd;
        } else if (ioctl(fd_, TU_RENDER_RESIZE_RESERVATION, &bytes)) {
            return errno;
        }
        capacity_ = bytes;
        return 0;
    }

    int fd_ = -1;
    uint64_t used_ = 0, capacity_ = 0;
};
}
