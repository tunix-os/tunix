// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sched.h>

namespace tunix::scheduling {
inline bool valid_policy(int policy) {
    return policy == SCHED_OTHER || policy == SCHED_FIFO || policy == SCHED_RR;
}

inline bool valid_parameters(int policy, int priority) {
    return policy == SCHED_OTHER
               ? priority == 0
               : valid_policy(policy) && priority >= TU_SCHED_RT_MIN && priority <= TU_SCHED_RT_MAX;
}
}
