// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/clock.hpp>
#include <kernel/preempt.hpp>
#include <kernel/smp.hpp>
#include <kernel/wait.hpp>
#include <kernel/boot_cpu_array.hpp>

namespace kernel::thread {
namespace {
struct WallWait;

struct alignas(64) Shard {
    SpinLock lock;
    WallWait* head = nullptr;
};

BootCpuArray<Shard> shards;

// Stack storage is pinned by shard membership. The step path locks a
// shard before entering a wait queue. Queue predicates use only atomic clock
// publication and expiry state, so they never acquire a shard lock.
struct WallWait {
    Shard& shard;
    WaitQueue& queue;
    Thread& thread;
    const uint64_t deadline;
    uint64_t admitted;
    bool expired = false;
    WallWait* next;
    WallWait** previous;

    WallWait(WaitQueue& queue, uint64_t deadline)
        : shard(shards[x86::current_cpu().id.value]), queue(queue), thread(*current()),
          deadline(deadline) {
        LockedIrq guard(shard.lock);
        admitted = clock::realtime_generation();
        prepend(shard.head);
    }

    ~WallWait() {
        LockedIrq guard(shard.lock);
        unlink();
    }

    void prepend(WallWait*& head) {
        previous = &head;
        next = head;
        if (next)
            next->previous = &this->next;
        head = this;
    }

    void unlink() {
        *previous = next;
        if (next)
            next->previous = previous;
    }

    bool elapsed() const {
        return __atomic_load_n(&expired, __ATOMIC_ACQUIRE);
    }
};
}

bool prepare_realtime_waiters(size_t aps) {
    return shards.prepare(aps);
}

void recheck_realtime_waiters(uint64_t generation, bool previous_valid, uint64_t previous,
                              uint64_t replacement) {
    for (unsigned i = 0, online = smp::online_count(); i < online; ++i) {
        auto& shard = shards[i];
        // Keep the unvisited head live until the shard is drained. Concurrent
        // departure can unlink from either list. New arrivals stay on head
        // and cannot extend this clock step's work.
        WallWait* unvisited;
        {
            LockedIrq guard(shard.lock);
            unvisited = shard.head;
            shard.head = nullptr;
            if (unvisited)
                unvisited->previous = &unvisited;
        }
        for (;;) {
            LockedIrq guard(shard.lock);
            auto* waiter = unvisited;
            if (!waiter)
                break;
            waiter->unlink();
            waiter->prepend(shard.head);
            if (waiter->admitted == generation)
                continue;
            if (waiter->deadline <= replacement || (previous_valid && waiter->deadline <= previous))
                __atomic_store_n(&waiter->expired, true, __ATOMIC_RELEASE);
            waiter->queue.recheck(waiter->thread);
        }
    }
}

WaitResult WaitQueue::wait_realtime(Predicate predicate, void* context, uint64_t deadline,
                                    bool interruptible) {
    if (!predicate || !preempt::can_block())
        return WaitResult::invalid;
    WallWait registration(*this, deadline);

    struct Probe {
        Predicate predicate;
        void* context;
        const WallWait& registration;
        uint64_t generation = 0;
        bool ready = false;
        bool expired = false;
    } probe{predicate, context, registration};

    for (;;) {
        clock::RealtimeSample sample;
        if (!clock::realtime_sample(sample))
            return WaitResult::clock_unavailable;
        probe.expired = registration.elapsed();
        const uint64_t remaining =
            sample.wall < deadline && !probe.expired ? deadline - sample.wall : 0;
        const bool past = remaining == 0;
        const auto room = UINT64_MAX - 1 - sample.monotonic;
        const auto monotonic = past ? 0 : sample.monotonic + (remaining < room ? remaining : room);
        probe.generation = sample.generation;
        const auto result = wait(
            [](void* raw) {
                auto& probe = *static_cast<Probe*>(raw);
                probe.ready = probe.predicate(probe.context);
                return probe.ready || clock::realtime_generation() != probe.generation ||
                       (!probe.expired && probe.registration.elapsed());
            },
            &probe, monotonic, interruptible);
        if (result == WaitResult::interrupted || result == WaitResult::invalid || probe.ready)
            return result;
        if (result == WaitResult::timed_out && past)
            return result;
        // An old monotonic timer can fire after a backward step. Re-read the
        // UTC anchor before declaring expiry. A forward step crossing the
        // target stays latched even if UTC steps back before we are scheduled.
    }
}
}
