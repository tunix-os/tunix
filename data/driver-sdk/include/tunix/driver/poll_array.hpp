// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace service::control {
/// Retry admission after resource pressure without polling a full listener.
inline constexpr uint64_t admission_retry_ns = 25000000ull;

/// Dispatcher-owned storage for one readiness snapshot.
struct PollArray {
    PollArray() = default;
    PollArray(const PollArray&) = delete;
    PollArray& operator=(const PollArray&) = delete;

    pollfd initial[16];
    pollfd* data = initial;
    size_t capacity = sizeof(initial) / sizeof(initial[0]);

    ~PollArray() {
        if (data != initial)
            free(data);
    }

    bool reserve(size_t count) {
        if (count <= capacity)
            return true;
        // Active records follow the architectural descriptor ceiling.
        const auto next = capacity > SIZE_MAX / 2 || capacity * 2 < count ? count : capacity * 2;
        if (next > SIZE_MAX / sizeof(pollfd))
            return false;
        auto* storage =
            static_cast<pollfd*>(realloc(data == initial ? nullptr : data, next * sizeof(pollfd)));
        if (!storage)
            return false;
        if (data == initial)
            memcpy(storage, initial, sizeof(initial));
        data = storage;
        capacity = next;
        return true;
    }
};
}
