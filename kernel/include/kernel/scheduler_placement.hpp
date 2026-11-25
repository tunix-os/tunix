#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::sched {
struct PlacementCpu {
    unsigned load = 0;
    uint64_t siblings = 0;
};

// Hints only: callers revalidate affinity/pins under Thread ownership. Prefer
// unused physical cores, then idle logical CPUs. Locality may cost at most one
// additional runnable task, and never overrides an idle eligible CPU.
inline unsigned place(const PlacementCpu* cpus, unsigned count, uint64_t allowed,
                      uint64_t preferred, unsigned previous) {
    unsigned minimum = UINT32_MAX;
    for (unsigned cpu = 0; cpu < count; ++cpu)
        if (allowed & (1ull << cpu))
            if (cpus[cpu].load < minimum)
                minimum = cpus[cpu].load;
    unsigned best = UINT32_MAX, best_class = UINT32_MAX, best_load = UINT32_MAX;
    bool best_local = false;
    for (unsigned cpu = 0; cpu < count; ++cpu) {
        if (!(allowed & (1ull << cpu)))
            continue;
        const auto load = cpus[cpu].load;
        const bool local = preferred & (1ull << cpu);
        if (load > minimum && (!minimum || !local || load - minimum > 1))
            continue;
        unsigned category = load ? 2 : 0;
        if (!load) {
            auto siblings = cpus[cpu].siblings;
            while (siblings) {
                const auto peer = unsigned(__builtin_ctzll(siblings));
                siblings &= siblings - 1;
                if (peer < count && cpus[peer].load) {
                    category = 1;
                    break;
                }
            }
        }
        if (category < best_class ||
            (category == best_class &&
             (local > best_local ||
              (local == best_local &&
               (load < best_load || (load == best_load && cpu == previous)))))) {
            best = cpu;
            best_class = category;
            best_load = load;
            best_local = local;
        }
    }
    return best;
}

// Refine the normal winner only within its LLC. Keep the previous-CPU tie and
// the whole-idle-core preference. Owner observations may change after selection.
template <typename Matches>
unsigned pair_on_tie(const PlacementCpu* cpus, unsigned count, uint64_t allowed,
                     uint64_t llc, unsigned previous, unsigned best, Matches matches) {
    if (best >= count || best == previous)
        return best;
    const unsigned load = cpus[best].load;
    if (!load) {
        auto peers = cpus[best].siblings & ~(1ull << best);
        while (peers) {
            const unsigned peer = __builtin_ctzll(peers);
            if (peer < count && cpus[peer].load)
                break;
            peers &= peers - 1;
        }
        if (!peers)
            return best;
    }
    if (matches(best))
        return best;
    auto candidates = allowed & llc & ~(1ull << best);
    while (candidates) {
        const unsigned cpu = __builtin_ctzll(candidates);
        if (cpu < count && cpus[cpu].load == load && matches(cpu))
            return cpu;
        candidates &= candidates - 1;
    }
    return best;
}

// A push has already found an eligible idle destination. Preserve the peer
// rotation and LLC reach; refine only an equal, local choice on known cores.
template <typename Empty>
bool prefer_idle_core(unsigned candidate, unsigned selected, uint64_t llc, Empty empty) {
    return (llc & (1ull << candidate)) && (llc & (1ull << selected)) &&
           empty(candidate) && !empty(selected);
}

template <typename Busy>
bool any_cpu_busy(uint64_t cpus, Busy busy) {
    while (cpus) {
        if (busy(unsigned(__builtin_ctzll(cpus))))
            return true;
        cpus &= cpus - 1;
    }
    return false;
}

// Candidate CPUs are already restricted to the online, allowed LLC peers of
// an off-stack waiter. Check the whole SMT core, including disallowed siblings.
template <typename Siblings, typename Busy>
unsigned idle_peer_core(uint64_t candidates, Siblings siblings_of, Busy busy) {
    while (candidates) {
        const unsigned cpu = __builtin_ctzll(candidates);
        const auto siblings = siblings_of(cpu);
        candidates &= ~(siblings | (uint64_t(1) << cpu));
        if (siblings && !any_cpu_busy(siblings, busy))
            return cpu;
    }
    return UINT32_MAX;
}

// Embedded in an owning process group, never a user address space. Dispatch
// observations are CPU-sharded; refreshing the preferred LLC is infrequent.
// Values are approximate locality hints, never service entitlement or ownership.
template <unsigned CpuCount> class CacheGroup {
public:
    static constexpr uint64_t window = 100000000;

    uint64_t preferred() const {
        return __atomic_load_n(&preferred_, __ATOMIC_RELAXED);
    }

    void reset() {
        __atomic_add_fetch(&generation_, 1ull, __ATOMIC_RELAXED);
        __atomic_store_n(&preferred_, 0ull, __ATOMIC_RELAXED);
    }

    // Owner CPU, IRQs masked. No shared write on every dispatch.
    template <typename Llc> void observe(unsigned cpu, uint64_t now, uint64_t elapsed, Llc llc) {
        if (cpu >= CpuCount)
            return;
        auto& s = samples_[cpu];
        const auto generation = __atomic_load_n(&generation_, __ATOMIC_RELAXED);
        const auto stamp = __atomic_load_n(&s.stamp, __ATOMIC_RELAXED);
        auto service = __atomic_load_n(&s.service, __ATOMIC_RELAXED);
        if (__atomic_load_n(&s.generation, __ATOMIC_RELAXED) != generation || now < stamp ||
            now - stamp >= window)
            service = 0;
        else
            service = service * (window - (now - stamp)) / window;
        service += elapsed < window ? elapsed : window;
        if (service > window)
            service = window;
        __atomic_store_n(&s.service, service, __ATOMIC_RELAXED);
        __atomic_store_n(&s.stamp, now, __ATOMIC_RELAXED);
        __atomic_store_n(&s.generation, generation, __ATOMIC_RELAXED);
        auto refresh = __atomic_load_n(&refresh_, __ATOMIC_RELAXED);
        if (now < refresh || now - refresh < window ||
            !__atomic_compare_exchange_n(&refresh_, &refresh, now, false, __ATOMIC_RELAXED,
                                         __ATOMIC_RELAXED))
            return;
        uint64_t scores[CpuCount]{};
        for (unsigned i = 0; i < CpuCount; ++i) {
            const auto mask = llc(i);
            if (!mask || __atomic_load_n(&samples_[i].generation, __ATOMIC_RELAXED) != generation)
                continue;
            const auto time = __atomic_load_n(&samples_[i].stamp, __ATOMIC_RELAXED);
            if (now < time || now - time >= window)
                continue;
            const auto value = __atomic_load_n(&samples_[i].service, __ATOMIC_RELAXED);
            scores[__builtin_ctzll(mask)] += value * (window - (now - time)) / window;
        }
        unsigned best = cpu;
        for (unsigned i = 0; i < CpuCount; ++i)
            if (scores[i] > scores[best])
                best = i;
        if (__atomic_load_n(&generation_, __ATOMIC_RELAXED) == generation)
            __atomic_store_n(&preferred_, scores[best] ? llc(best) : 0, __ATOMIC_RELAXED);
    }

private:
    struct alignas(64) Sample {
        uint64_t stamp = 0, service = 0, generation = 0;
    } samples_[CpuCount];

    uint64_t generation_ = 1, refresh_ = 0, preferred_ = 0;
};
}
