// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Like Linux v6.12 fs/jbd2/journal.c, run each writable journal's timed
// commits in sleepable context independent of the page writeback worker.
#include <kernel/file_cache.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>

namespace kernel::cache {
namespace {
// IRQ protection covers links, arming and cancellation only. The timer is
// local to the worker. The FIFO exists solely for O(1) pressure assistance.
constinit SpinLock pressure_lock;
CommitWork *oldest = nullptr, *newest = nullptr;
}

bool CommitWork::start(void* context, thread::Function commit) {
    if (!commit || worker_ || stopping_)
        return false;
    context_ = context;
    commit_ = commit;
    worker_ = thread::create([](void* p) { static_cast<CommitWork*>(p)->run(); }, this);
    return worker_ != nullptr;
}

void CommitWork::unlink() {
    if (previous_)
        previous_->next_ = next_;
    else if (oldest == this)
        oldest = next_;
    if (next_)
        next_->previous_ = previous_;
    else if (newest == this)
        newest = previous_;
    next_ = previous_ = nullptr;
}

void CommitWork::schedule(uint64_t deadline_ns) {
    {
        LockedIrq guard(pressure_lock);
        if (stopping_ || deadline_ != UINT64_MAX)
            return;
        previous_ = newest;
        if (newest)
            newest->next_ = this;
        else
            oldest = this;
        newest = this;
        __atomic_store_n(&deadline_, deadline_ns, __ATOMIC_RELEASE);
    }
    events_.wake_one();
}

void CommitWork::expedite() {
    LockedIrq guard(pressure_lock);
    if (auto* work = oldest) {
        work->unlink();
        __atomic_store_n(&work->deadline_, uint64_t(0), __ATOMIC_RELEASE);
        // Retire cannot free the queue while this wake runs. The predicate
        // observes atomics only and never acquires the pressure lock.
        work->events_.wake_one();
    }
}

void CommitWork::run() {
    for (;;) {
        const auto due = __atomic_load_n(&deadline_, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE))
            return;
        if (due > clock::now()) {
            struct Observation {
                CommitWork& work;
                uint64_t due;
            } observed{*this, due};

            const auto result = events_.wait(
                [](void* p) {
                    auto& o = *static_cast<Observation*>(p);
                    return __atomic_load_n(&o.work.stopping_, __ATOMIC_ACQUIRE) ||
                           __atomic_load_n(&o.work.deadline_, __ATOMIC_ACQUIRE) != o.due;
                },
                &observed, due);
            if (result != thread::WaitResult::ready && result != thread::WaitResult::timed_out)
                debug::panic("cache", "invalid journal wait");
            continue;
        }
        {
            LockedIrq guard(pressure_lock);
            if (stopping_)
                return;
            // A pressure request may only have advanced our deadline.
            // Re-arm before entering the filesystem so a new transaction
            // racing the return of this callback cannot lose its wakeup.
            unlink();
            __atomic_store_n(&deadline_, UINT64_MAX, __ATOMIC_RELEASE);
        }
        commit_(context_);
    }
}

void CommitWork::retire() {
    {
        LockedIrq guard(pressure_lock);
        __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
        unlink();
    }
    if (worker_) {
        events_.wake_one();
        if (thread::join(*worker_) != thread::WaitResult::ready)
            debug::panic("cache", "journal worker failed to retire");
        while (!thread::reap(*worker_))
            thread::yield();
        worker_ = nullptr;
    }
}
}
