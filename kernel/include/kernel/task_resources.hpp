// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/task_budget.hpp>

namespace kernel::task_resource {
/// Publish the runtime budgets before any thread or process is constructed.
void initialize(size_t managed_bytes, size_t thread_cost);
const Limits& limits();

// Move-only reservation, held until backing and object storage are reclaimed.
// Lifecycle mutations belong to the creator/off-stack owner, not arbitrary refs.
class Ticket {
public:
    Ticket() = default;
    ~Ticket();
    Ticket(const Ticket&) = delete;
    Ticket& operator=(const Ticket&) = delete;
    Ticket(Ticket&& other) noexcept;
    Ticket& operator=(Ticket&& other) noexcept;
    void commit();
    void retire();
    bool resize_user_backing(size_t bytes);

    size_t bytes() const {
        return bytes_;
    }

    uint64_t identity() const {
        return identity_;
    }

    Origin origin() const {
        return origin_;
    }

private:
    friend Error reserve(Ticket&, Kind, Origin, size_t);
    uint64_t identity_ = 0;
    size_t bytes_ = 0;
    Kind kind_ = Kind::thread;
    Origin origin_ = Origin::kernel;
    Phase phase_ = Phase::reserved;
};

Error reserve(Ticket& ticket, Kind kind, Origin origin, size_t bytes);
Statistics statistics();
}
