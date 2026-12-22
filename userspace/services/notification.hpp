// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

namespace tunix::service {
/**
 * Process-private notification pipe for multiple producers and one dispatcher.
 * Queue state remains authoritative. Initialize before producers start; publish
 * work before publish(). The consumer calls prepare_scan(), scans every covered
 * queue, then polls. Join producers before destruction. Errors never permit replay.
 * Cross-process use needs explicit shared backing and peer-lifetime ownership;
 * this helper does not provide it. Status methods return zero or positive errno.
 * @see [Notification contracts](service-dependencies.md)
 */
class Notification {
    int descriptors_[2]{-1, -1}; ///< Owned nonblocking CLOEXEC pipe endpoints.
    uint32_t pending_ = 0;       ///< Coalescing latch; queue contents remain authoritative.

public:
    Notification() = default;
    Notification(const Notification&) = delete;
    Notification& operator=(const Notification&) = delete;

    ~Notification() {
        for (int fd : descriptors_)
            if (fd >= 0)
                close(fd);
    }

    int initialize() {
        if (descriptors_[0] >= 0)
            return EBUSY;
        return pipe2(descriptors_, O_NONBLOCK | O_CLOEXEC) ? errno : 0;
    }

    int reader() const {
        return descriptors_[0];
    }

    // Borrowed endpoint, also used by the notification-saturation fixture.
    int writer() const {
        return descriptors_[1];
    }

    // Call after publishing queue state and dropping its lock. A full pipe
    // already guarantees readiness. Errors must be handled as backend failure;
    // they do not authorize replay of the work that preceded this notification.
    int publish(bool& saturated) {
        saturated = false;
        if (__atomic_exchange_n(&pending_, 1u, __ATOMIC_ACQ_REL))
            return 0;
        const uint8_t byte = 1;
        ssize_t result;
        do {
            result = write(writer(), &byte, 1);
        } while (result < 0 && errno == EINTR);
        if (result < 0 && errno == EAGAIN) {
            saturated = true;
            return 0;
        }
        return result == 1 ? 0 : result < 0 ? errno : EIO;
    }

    // Sole consumer: drain, clear the latch, THEN inspect every covered queue
    // before polling. A producer before the clear is covered by that scan; one
    // after it posts another byte. A delayed earlier writer only adds a harmless
    // extra scan. Never clear after scanning: that would lose a coalesced wake.
    // One bounded read avoids starvation under notification storms.
    int prepare_scan() {
        uint8_t bytes[256];
        const auto result = read(reader(), bytes, sizeof(bytes));
        if (!result)
            return EPIPE;
        if (result < 0 && errno != EAGAIN && errno != EINTR)
            return errno;
        __atomic_exchange_n(&pending_, 0u, __ATOMIC_ACQ_REL);
        return 0;
    }
};
}
