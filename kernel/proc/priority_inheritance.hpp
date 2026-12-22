// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "user_internal.hpp"
#include <kernel/futex_wait.hpp>

namespace kernel::user::inheritance {

struct Mutex;

struct Waiter {
    Task& task;
    FutexWaiter futex;
    Mutex* mutex = nullptr; ///< Graph lock, from admission through withdrawal.
    ObjectNode rank;
    uint64_t arrival = 0;
    bool ready = false; ///< Selection predicate published before queue wake.

    Waiter(Task& owner, const FutexKey& key)
        : task(owner), futex{&key, 0, false, false, nullptr, nullptr, owner.thread, {}} {}
};

struct Mutex {
    ObjectNode index;
    ObjectIndex waiters;
    task_resource::Ticket charge;
    Task* owner = nullptr;
    thread::PrioritySource* donation = nullptr;
    Waiter* selected = nullptr;
    uint64_t next_arrival = 1;
    bool available = false;
};

extern SpinLock graph;

Mutex* prepare();
void dispose(Mutex*);
unsigned __int128 identity(const FutexKey&);

// Acquire/release run inside the graph lock and the checked VM transition.
bool can_acquire(const FutexKey&, const Waiter*);
Mutex& acquire(const FutexKey&, Mutex*& prepared, Task&, thread::PrioritySource&, Waiter*);
Mutex* release(Mutex&, bool available);

long enroll(Waiter&, Mutex*& prepared);
Mutex* withdraw(Waiter&);
void reprioritize(Task&);

}
