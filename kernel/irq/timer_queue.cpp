// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/timer.hpp>

namespace kernel::timer {
bool Queue::insert(Timer& timer) {
    if (timer.queue)
        return false;
    const auto key = (static_cast<unsigned __int128>(timer.deadline) << 64) | uintptr_t(&timer);
    if (!tree_.insert(timer.node, key, &timer))
        return false;
    timer.queue = this;
    if (!minimum_ || key < minimum_->node.key)
        minimum_ = &timer;
    return true;
}

bool Queue::remove(Timer& timer) {
    if (timer.queue != this || !tree_.remove(timer.node))
        return false;
    timer.queue = nullptr;
    if (minimum_ == &timer) {
        auto* node = tree_.lower_bound(0);
        minimum_ = node ? static_cast<Timer*>(node->object) : nullptr;
    }
    return true;
}
}
