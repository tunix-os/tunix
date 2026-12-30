// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::sched {
/** Per-thread timing hint for a synchronous exchange. The running owner
 * updates it and an off-stack waker may inspect it under the thread lock.
 * Times use a common TSC. No peer identity, affinity or priority is cached. */
class HandoffHistory {
    uint64_t last_{};
    uint8_t skip_ = 1, backoff_{};

    bool recent(uint64_t now, uint64_t window) const {
        return last_ && window && now - last_ <= 4 * window;
    }

public:
    /// Two short gaps distinguish a conversation from a pair of isolated events.
    bool begin(uint64_t now, uint64_t window) {
        const bool warm = recent(now, window);
        last_ = now;
        if (!warm) {
            skip_ = 1;
            backoff_ = 0;
            return false;
        }
        if (!skip_)
            return true;
        --skip_;
        return false;
    }

    /// Do not move a previously busy thread to another LLC after a long sleep.
    bool active(uint64_t now, uint64_t window) const {
        return !skip_ && recent(now, window);
    }

    void hit() {
        backoff_ = 0;
    }

    /// Skip 1, 3, 7, ... probes on misses. Backoff never delays a normal sleep.
    void miss() {
        if (backoff_ < 31)
            backoff_ = 2 * backoff_ + 1;
        skip_ = backoff_;
    }
};

struct PlacementCpu {
    unsigned load = 0;
    uint64_t siblings = 0;
};

/// Hints only: callers revalidate affinity/pins under Thread ownership. Prefer
/// unused physical cores, then idle logical CPUs. Locality may cost at most one
/// additional runnable task, and never overrides an idle eligible CPU.
template <typename Cpus, typename Allowed, typename Preferred, typename Siblings>
unsigned place(const Cpus& cpus, unsigned count, const Allowed& allowed, const Preferred& preferred,
               unsigned previous, Siblings sibling_word) {
    const unsigned words = count / 64 + bool(count % 64);

    struct Candidate {
        unsigned cpu = UINT32_MAX, category = UINT32_MAX, load = UINT32_MAX;
    };

    Candidate nearest[2]; // Best outside and inside the preferred LLC.
    uint64_t eligible = 0, local_word = 0;
    for (unsigned cpu = 0; cpu < count; ++cpu) {
        if (!(cpu % 64)) {
            eligible = allowed[cpu / 64];
            local_word = preferred[cpu / 64];
        }
        if (!(eligible & (1ull << (cpu % 64))))
            continue;
        const auto load = cpus[cpu].load;
        const bool local = local_word & (1ull << (cpu % 64));
        unsigned category = load ? 2 : 0;
        for (unsigned w = 0; !category && w < words; ++w) {
            auto siblings = sibling_word(cpu, w);
            while (siblings) {
                const unsigned peer = w * 64 + unsigned(__builtin_ctzll(siblings));
                if (peer != cpu && peer < count && cpus[peer].load) {
                    category = 1;
                    break;
                }
                siblings &= siblings - 1;
            }
        }
        auto& best = nearest[local];
        if (category < best.category ||
            (category == best.category &&
             (load < best.load || (load == best.load && cpu == previous))))
            best = {cpu, category, load};
    }
    const auto& remote = nearest[0];
    const auto& local = nearest[1];
    if (local.category != remote.category)
        return local.category < remote.category ? local.cpu : remote.cpu;
    if (local.load <= remote.load || (remote.load && local.load - remote.load == 1))
        return local.cpu;
    return remote.cpu;
}

inline unsigned place(const PlacementCpu* cpus, unsigned count, uint64_t allowed,
                      uint64_t preferred, unsigned previous) {
    if (count > 64)
        return UINT32_MAX;
    return place(cpus, count, &allowed, &preferred, previous,
                 [cpus](unsigned cpu, unsigned) { return cpus[cpu].siblings; });
}

/// Refine the normal winner only within its LLC. Keep the previous-CPU tie and
/// the whole-idle-core preference. Owner observations may change after selection.
template <typename Cpus, typename Allowed, typename Local, typename Siblings, typename Matches>
unsigned pair_on_tie(const Cpus& cpus, unsigned count, const Allowed& allowed, const Local& llc,
                     unsigned previous, unsigned best, Siblings sibling_word, Matches matches) {
    if (best >= count || best == previous)
        return best;
    const unsigned words = count / 64 + bool(count % 64);
    const unsigned load = cpus[best].load;
    if (!load) {
        bool occupied = false;
        for (unsigned w = 0; w < words && !occupied; ++w) {
            auto peers = sibling_word(best, w);
            while (peers) {
                const unsigned peer = w * 64 + unsigned(__builtin_ctzll(peers));
                if (peer < count && cpus[peer].load) {
                    occupied = true;
                    break;
                }
                peers &= peers - 1;
            }
        }
        if (!occupied)
            return best;
    }
    if (matches(best))
        return best;
    for (unsigned w = 0; w < words; ++w) {
        auto candidates = allowed[w] & llc[w];
        while (candidates) {
            const unsigned cpu = w * 64 + unsigned(__builtin_ctzll(candidates));
            if (cpu != best && cpu < count && cpus[cpu].load == load && matches(cpu))
                return cpu;
            candidates &= candidates - 1;
        }
    }
    return best;
}

template <typename Matches>
unsigned pair_on_tie(const PlacementCpu* cpus, unsigned count, uint64_t allowed, uint64_t llc,
                     unsigned previous, unsigned best, Matches matches) {
    if (count > 64)
        return best;
    return pair_on_tie(
        cpus, count, &allowed, &llc, previous, best,
        [cpus](unsigned cpu, unsigned) { return cpus[cpu].siblings; }, matches);
}

/// A push has already found an eligible idle destination. Preserve the peer
/// rotation and LLC reach; refine only an equal, local choice on known cores.
template <typename Empty>
bool prefer_idle_core(unsigned candidate, unsigned selected, uint64_t llc, Empty empty) {
    return (llc & (1ull << candidate)) && (llc & (1ull << selected)) && empty(candidate) &&
           !empty(selected);
}

template <typename Busy> bool any_cpu_busy(uint64_t cpus, Busy busy) {
    while (cpus) {
        if (busy(unsigned(__builtin_ctzll(cpus))))
            return true;
        cpus &= cpus - 1;
    }
    return false;
}

// A physical core's logical CPUs can straddle bitmap words. Query every
// other online sibling, even when its CPU is outside the task's affinity.
template <class Siblings, class Matches>
bool any_sibling(unsigned cpu, unsigned count, Siblings siblings, Matches matches) {
    const unsigned words = count / 64 + bool(count % 64);
    for (unsigned word = 0; word < words; ++word) {
        auto members = siblings(cpu, word);
        if (word == cpu / 64)
            members &= ~(uint64_t(1) << (cpu % 64));
        while (members) {
            const unsigned peer = word * 64 + unsigned(__builtin_ctzll(members));
            if (peer < count && matches(peer))
                return true;
            members &= members - 1;
        }
    }
    return false;
}

// Candidate CPUs are already restricted to the online, allowed LLC peers of
// an off-stack waiter. Check the whole SMT core, including disallowed siblings.
template <class Candidates, class Siblings, class Busy>
unsigned idle_peer_core(unsigned count, Candidates candidates_of, Siblings siblings_of, Busy busy) {
    const unsigned words = count / 64 + bool(count % 64);
    for (unsigned word = 0; word < words; ++word) {
        auto candidates = candidates_of(word);
        while (candidates) {
            const unsigned bit = __builtin_ctzll(candidates);
            const unsigned cpu = word * 64 + bit;
            if (cpu >= count)
                break;
            const auto siblings = siblings_of(cpu, word);
            candidates &= ~(siblings | (uint64_t(1) << bit));
            if ((siblings & (uint64_t(1) << bit)) && !busy(cpu) &&
                !any_sibling(cpu, count, siblings_of, busy))
                return cpu;
        }
    }
    return UINT32_MAX;
}

template <typename Siblings, typename Busy>
unsigned idle_peer_core(uint64_t candidates, Siblings siblings_of, Busy busy) {
    return idle_peer_core(
        64, [=](unsigned) { return candidates; },
        [&](unsigned cpu, unsigned) { return siblings_of(cpu); }, busy);
}

// Embedded in an owning process group, never a user address space. Dispatch
// observations are CPU-sharded; refreshing the preferred LLC is infrequent.
// Values are approximate locality hints, never service entitlement or ownership.
class CacheGroup {
public:
    static constexpr uint64_t window = 100000000;

    unsigned preferred_cpu() const {
        return __atomic_load_n(&preferred_, __ATOMIC_RELAXED);
    }

    void reset() {
        __atomic_add_fetch(&generation_, 1ull, __ATOMIC_RELAXED);
        __atomic_store_n(&preferred_, UINT32_MAX, __ATOMIC_RELAXED);
    }

    // Owner CPU, IRQs masked. No shared write on every dispatch.
    struct alignas(64) Sample {
        uint64_t stamp = 0, service = 0, generation = 0;
    };

    template <typename Samples, typename Llc>
    void observe(unsigned cpu, uint64_t now, uint64_t elapsed, unsigned count, Samples sample,
                 Llc llc) {
        if (cpu >= count)
            return;
        auto& s = sample(cpu);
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
        // Score each LLC once using its lowest logical CPU as its identity.
        // Membership comes from immutable topology, so refresh needs no scratch.
        const unsigned words = count / 64 + bool(count % 64);
        unsigned best = UINT32_MAX;
        uint64_t highest = 0;
        for (unsigned leader = 0; leader < count; ++leader) {
            unsigned first = 0;
            while (first < words && !llc(leader, first))
                ++first;
            if (first == words ||
                first * 64 + unsigned(__builtin_ctzll(llc(leader, first))) != leader)
                continue;
            uint64_t score = 0;
            for (unsigned w = first; w < words; ++w) {
                auto members = llc(leader, w);
                while (members) {
                    const unsigned i = w * 64 + unsigned(__builtin_ctzll(members));
                    members &= members - 1;
                    if (i >= count)
                        continue;
                    const auto& member = sample(i);
                    const auto time = __atomic_load_n(&member.stamp, __ATOMIC_RELAXED);
                    if (now < time || now - time >= window ||
                        __atomic_load_n(&member.generation, __ATOMIC_RELAXED) != generation)
                        continue;
                    const auto value = __atomic_load_n(&member.service, __ATOMIC_RELAXED);
                    score += value * (window - (now - time)) / window;
                }
            }
            if (score > highest || (score && score == highest && leader == cpu)) {
                highest = score;
                best = leader;
            }
        }
        if (__atomic_load_n(&generation_, __ATOMIC_RELAXED) == generation)
            __atomic_store_n(&preferred_, best, __ATOMIC_RELAXED);
    }

private:
    uint64_t generation_ = 1, refresh_ = 0;
    unsigned preferred_ = UINT32_MAX;
};
}
