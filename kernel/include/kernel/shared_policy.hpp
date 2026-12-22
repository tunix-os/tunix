// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/shared_rates.hpp>
#include <kernel/cpu_bitmap.hpp>

namespace kernel::sched {
class SharedPolicy;
enum class SharedState : uint8_t { detached, ready, running, pending, sleeping };
enum class SharedStop : uint8_t { ready, blocked, retired };

struct SharedTask {
    bool initialize(uint64_t identity, uint32_t weight, uint64_t request, unsigned cpus = 1);

    const SharedPolicy* owner() const {
        return owner_;
    }

    SharedState state() const {
        return state_;
    }

    uint64_t identity() const {
        return identity_;
    }

    uint64_t allowed(size_t word = 0) const {
        return allowed_[word];
    }

    uint64_t rate() const {
        return rate_;
    }

    uint64_t remaining() const {
        return remaining_;
    }

    __int128 lag() const {
        return lag_;
    } // Units of 2^-32 ns; retained across migration.

    unsigned cpu() const {
        return cpu_;
    }

    const SharedTask* next_member() const {
        return next_;
    }

private:
    friend class SharedPolicy;
    SharedPolicy* owner_ = nullptr;
    SharedState state_ = SharedState::detached;
    SharedTask *previous_ = nullptr, *next_ = nullptr;
    bool committed_ = false; // Rebuilt from CPU dispatch commitments during plan().
    unsigned cpu_ = UINT32_MAX;
    uint32_t weight_ = 0;
    x86::CpuBitmap allowed_;
    uint64_t identity_ = 0, request_ = 0, remaining_ = 0, rate_ = 0;
    uint64_t protection_ = 0;
    __int128 lag_ = 0;
};

struct SharedDecision {
    bool preempt = false;
    uint64_t after_ns = UINT64_MAX;
};

// Serialize every operation under one domain lock, with IRQs masked. A claim
// owns its CPU slot before the adapter drops that lock for Thread validation.
// stop() is exclusively an OFF-STACK operation. Ready stops enter pending;
// publish() joins policy and Thread queue publication in the same lock scope.
// All owned states require a lifetime lease, including sleeping and pending.
class SharedPolicy {
    struct Slot {
        SharedTask *running{}, *selected{}, *dispatch{}, *previous{};
        unsigned parent{};
        uint64_t seen{};
        bool fixed{}, notify{};
    };

public:
    /** Prepared outside the shared lock. Domains use dense local CPU
     * ordinals, independent of both firmware IDs and system-wide CPU IDs. */
    struct Layout {
        bool prepare(unsigned cpus);

    private:
        friend class SharedPolicy;
        unsigned count = 0;
        Slot inline_slot;
        uint64_t inline_mask{};
        OwnedArray<Slot> slots;
        OwnedArray<uint64_t> mask;
        OwnedArray<unsigned> search;
    };

    struct Mask {
        const uint64_t* bits;
        unsigned words;
    };

    static constexpr uint64_t scale = SharedRates::scale;
    static constexpr __int128 lag_limit = __int128(1) << 90;

    // Empty, quiescent domain; scratch must outlive every subsequent operation.
    void provide(SharedRates::Workspace& workspace) {
        allocator_.provide(workspace);
    }

    bool configure(Layout&&); // Empty, quiescent domain only.
    bool admit(SharedTask&, uint64_t now, Mask allowed);
    bool publish(SharedTask&, uint64_t now, Mask allowed);
    bool extract(SharedTask&, uint64_t now); // Off-CPU ready/pending/sleeping only.
    bool affinity(SharedTask&, uint64_t now, Mask allowed);
    bool reweight(SharedTask&, uint64_t now, uint32_t weight);
    bool request_length(SharedTask&, uint64_t now, uint64_t request);
    bool begin(unsigned cpu, uint64_t now, uint64_t protection, SharedTask*& out);
    bool stop(unsigned cpu, uint64_t now, SharedStop disposition);
    bool observe(unsigned cpu, uint64_t now, SharedDecision& out, uint64_t event_floor);
    bool take_notification(unsigned cpu);
    bool claimable(unsigned cpu) const;

#if __STDC_HOSTED__
    bool configure(unsigned count) {
        Layout prepared;
        return prepared.prepare(count) && configure(static_cast<Layout&&>(prepared));
    }

    bool admit(SharedTask& task, uint64_t now, uint64_t allowed) {
        return admit(task, now, {&allowed, 1});
    }

    bool publish(SharedTask& task, uint64_t now, uint64_t allowed) {
        return publish(task, now, {&allowed, 1});
    }

    bool affinity(SharedTask& task, uint64_t now, uint64_t allowed) {
        return affinity(task, now, {&allowed, 1});
    }

    uint64_t notifications() {
        uint64_t bits = 0;
        for (unsigned i = 0; i < cpus() && i < 64; ++i)
            if (take_notification(i))
                bits |= uint64_t(1) << i;
        return bits;
    }
#endif
#if TUNIX_SELF_TESTS
    const SharedTask* selected(unsigned cpu) const {
        return slot(cpu).selected;
    }

    const SharedTask* running(unsigned cpu) const {
        return slot(cpu).running;
    }
#endif

    const SharedTask* first_member() const {
        return first_;
    }

    unsigned cpus() const {
        return layout_.count;
    }

    unsigned owned() const {
        return owned_;
    }

    unsigned active() const {
        return active_;
    }

#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    uint64_t rebuilds() const {
        return rebuilds_;
    }

    uint64_t flows() const {
        return allocator_.flows();
    }
#endif

    uint64_t clock() const {
        return observed_;
    }

private:
    bool advance(uint64_t now);
    void refresh();
    void plan();
    bool claim(SharedTask*);
    bool accepts(const SharedTask&, Mask) const;
    bool update_allowed(SharedTask&, Mask);
    void notify_running(uint64_t bits, unsigned word);

    unsigned words() const {
        return 1 + (cpus() - 1) / 64;
    }

    const uint64_t* domain_mask() const {
        return layout_.mask.size ? layout_.mask.data : &layout_.inline_mask;
    }

    Slot& slot(unsigned cpu) {
        return layout_.slots.size ? layout_.slots[cpu] : layout_.inline_slot;
    }

    const Slot& slot(unsigned cpu) const {
        return layout_.slots.size ? layout_.slots[cpu] : layout_.inline_slot;
    }

    void remove(SharedTask&);
    static bool active(const SharedTask&);
    static bool before(const SharedTask&, const SharedTask&);
    static bool deadline_before(const SharedTask&, const SharedTask&);
    SharedRates allocator_;
    SharedTask* first_ = nullptr;
    Layout layout_;
    uint64_t observed_ = 0, search_id_ = 0;
#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    uint64_t rebuilds_ = 0;
#endif
    unsigned owned_ = 0, active_ = 0, selected_count_ = 0;
};
}
