// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "notification.hpp"
#include "shared_event.hpp"
#include <tunix/ipc.h>
#include <new>

namespace tunix::service {

/// Owns the notification for a process's worker completion queues. Only the
/// dispatcher calls prepare_scan/wait; workers call publish after dropping their
/// queue lock. Initialize before starting workers, destroy after joining them.
/// No endpoint is delegated to clients and no live instance may be forked.
class CompletionNotification {
    Notification pipe_;
    EventState* state_{};
    uint64_t observed_{};
    bool initialized_{};

public:
    CompletionNotification() = default;
    CompletionNotification(const CompletionNotification&) = delete;
    CompletionNotification& operator=(const CompletionNotification&) = delete;

    ~CompletionNotification() {
        if (state_)
            munmap(state_, 4096);
    }

    // The shared backend consumes one page/one existing shared-object quota
    /// charge, with one temporary FD during setup. No silent resource fallback:
    /// callers explicitly select the pipe backend when they need that policy.
    int initialize(bool shared) {
        if (initialized_)
            return EBUSY;
        if (!shared) {
            const int error = pipe_.initialize();
            initialized_ = !error;
            return error;
        }
        const int fd = tunix_shm_create(4096, O_CLOEXEC);
        if (fd < 0)
            return errno;
        void* mapping = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        const int error = mapping == MAP_FAILED ? errno : 0;
        // The mapping retains backing; neither workers nor dispatcher need an
        // exported descriptor or a capability that could be transferred later.
        close(fd);
        if (error)
            return error;
        state_ = new (mapping) EventState{};
        initialized_ = true;
        return 0;
    }

    // Borrowed pipe endpoints; -1 for shared events. A negative poll entry is
    // ignored, so callers can retain one fixed descriptor array for both paths.
    int reader() const {
        return pipe_.reader();
    }

    int writer() const {
        return pipe_.writer();
    }

    int publish(bool& saturated, bool* kernel_call = nullptr) {
        if (!state_)
            return pipe_.publish(saturated);
        saturated = false;
        return SharedEvent{*state_}.publish(kernel_call);
    }

    // Capture BEFORE looking at queues, including terminal response records.
    // A publication between that scan and wait must cause immediate reinspection.
    int prepare_scan() {
        if (!state_)
            return pipe_.prepare_scan();
        observed_ = SharedEvent{*state_}.observe();
        return 0;
    }

    int wait_many(DirectionalEvent** peers, unsigned peers_count, pollfd* fds, unsigned count,
                  uint64_t deadline, bool& event_ready, bool fast_rescan = false,
                  bool* kernel_call = nullptr, bool* parked = nullptr,
                  WaitObservation* obs = nullptr) {
        if (!state_) {
            errno = EINVAL; // Multi-source peers require the explicitly shared backend.
            return -1;
        }
        return SharedEvent{*state_}.wait_many(observed_, peers, peers_count, fds, count, deadline,
                                              event_ready, fast_rescan, kernel_call, parked, obs);
    }

    int wait(pollfd* fds, unsigned count, uint64_t deadline, bool& event_ready) {
        event_ready = false;
        if (state_)
            return SharedEvent{*state_}.wait(observed_, fds, count, deadline, event_ready);

        int timeout = -1;
        if (deadline != UINT64_MAX) {
            timespec now{};
            if (clock_gettime(CLOCK_MONOTONIC, &now))
                return -1;
            const uint64_t ns = uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
            const uint64_t remaining = deadline > ns ? deadline - ns : 0;
            const uint64_t ms = remaining / 1000000 + !!(remaining % 1000000);
            timeout = ms > INT32_MAX ? INT32_MAX : int(ms);
        }
        return poll(fds, count, timeout);
    }
};
}
