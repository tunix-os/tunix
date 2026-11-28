#pragma once
#include <kernel/shared_rates.hpp>

namespace kernel::sched {
class SharedPolicy;
enum class SharedState : uint8_t { detached, ready, running, pending, sleeping };
enum class SharedStop : uint8_t { ready, blocked, retired };

struct SharedTask {
    bool initialize(uint64_t identity, uint32_t weight, uint64_t request);

    const SharedPolicy* owner() const {
        return owner_;
    }

    SharedState state() const {
        return state_;
    }

    uint64_t identity() const {
        return identity_;
    }

    uint64_t allowed() const {
        return allowed_;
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

    const SharedTask* next_member() const { return next_; }

private:
    friend class SharedPolicy;
    SharedPolicy* owner_ = nullptr;
    SharedState state_ = SharedState::detached;
    SharedTask *previous_ = nullptr, *next_ = nullptr;
    bool committed_ = false; // Rebuilt from CPU dispatch commitments during plan().
    unsigned cpu_ = UINT32_MAX;
    uint32_t weight_ = 0;
    uint64_t identity_ = 0, allowed_ = 0, request_ = 0, remaining_ = 0, rate_ = 0;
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
public:
    static constexpr unsigned max_cpus = SharedRates::max_cpus;
    static constexpr uint64_t scale = SharedRates::scale;
    static constexpr __int128 lag_limit = __int128(1) << 90;

    // Empty, quiescent domain; scratch must outlive every subsequent operation.
    void provide(SharedRates::Workspace& workspace) {
        allocator_.provide(workspace);
    }

    bool configure(uint64_t cpus); // Empty, quiescent domain only.
    bool admit(SharedTask&, uint64_t now, uint64_t allowed);
    bool publish(SharedTask&, uint64_t now, uint64_t allowed);
    bool extract(SharedTask&, uint64_t now); // Off-CPU ready/pending/sleeping only.
    bool affinity(SharedTask&, uint64_t now, uint64_t allowed);
    bool reweight(SharedTask&, uint64_t now, uint32_t weight);
    bool request_length(SharedTask&, uint64_t now, uint64_t request);
    bool begin(unsigned cpu, uint64_t now, uint64_t protection, SharedTask*& out);
    bool stop(unsigned cpu, uint64_t now, SharedStop disposition);
    bool observe(unsigned cpu, uint64_t now, SharedDecision& out, uint64_t event_floor);
    uint64_t notifications(); // Consume enqueue-before-notify publication mask.
    bool claimable(unsigned cpu) const;
#if TUNIX_SELF_TESTS
    const SharedTask* selected(unsigned cpu) const {
        return selected_[cpu];
    }

    const SharedTask* running(unsigned cpu) const {
        return running_[cpu];
    }
#endif

    const SharedTask* first_member() const { return first_; }

    uint64_t cpus() const {
        return cpus_;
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
    bool claim(SharedTask*, uint64_t& seen, uint64_t fixed);
    void remove(SharedTask&);
    static bool active(const SharedTask&);
    static bool before(const SharedTask&, const SharedTask&);
    static bool deadline_before(const SharedTask&, const SharedTask&);
    SharedRates allocator_;
    SharedTask* first_ = nullptr;
    SharedTask* running_[max_cpus]{};
    SharedTask* selected_[max_cpus]{};
    SharedTask* dispatch_[max_cpus]{};
    uint64_t cpus_ = 0, observed_ = 0, notify_ = 0;
#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    uint64_t rebuilds_ = 0;
#endif
    unsigned owned_ = 0, active_ = 0, selected_count_ = 0;
};
}
