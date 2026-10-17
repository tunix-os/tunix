#include <kernel/shared_rates.hpp>

namespace kernel::sched {
uint64_t SharedRates::cut(const uint64_t* demands, const uint64_t* masks, unsigned members_count,
                          uint64_t cpus, uint64_t& tasks, unsigned& processors) {
#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    ++flows_;
#endif
    // Aggregate equal affinity masks: a cut must contain all tasks sharing a
    // mask or none of them. This changes no capacity constraints, and avoids
    // one flow vertex per thread for the common pinned/flexible mixtures.
    uint64_t grouped_masks[max_tasks], grouped_demands[max_tasks]{}, members[max_tasks]{};
    unsigned count = 0;
    for (unsigned i = 0; i < members_count; ++i) {
        unsigned group = 0;
        while (group < count && grouped_masks[group] != masks[i])
            ++group;
        if (group == count)
            grouped_masks[count++] = masks[i];
        grouped_demands[group] += demands[i];
        members[group] |= 1ull << i;
    }
    unsigned cpu_vertex[max_cpus]{}, cpu_count = 0;
    for (unsigned cpu = 0; cpu < max_cpus; ++cpu)
        if (cpus & (1ull << cpu))
            cpu_vertex[cpu] = count + cpu_count++;
    const unsigned source = count + cpu_count, sink = source + 1, size = sink + 1;
    uint64_t total = 0;
    for (unsigned i = 0; i < count; ++i)
        total += grouped_demands[i];
    for (unsigned i = 0; i < size; ++i)
        for (unsigned j = 0; j < size; ++j)
            residual_[i][j] = 0;
    for (unsigned i = 0; i < count; ++i) {
        residual_[source][i] = grouped_demands[i];
        auto allowed = grouped_masks[i];
        while (allowed) {
            const auto cpu = unsigned(__builtin_ctzll(allowed));
            allowed &= allowed - 1;
            residual_[i][cpu_vertex[cpu]] = total + scale; // More than any finite cut.
        }
    }
    for (unsigned cpu = 0; cpu < cpu_count; ++cpu)
        residual_[count + cpu][sink] = scale;
    uint64_t flow = 0;
    for (;;) {
        int parent[nodes];
        for (unsigned i = 0; i < size; ++i)
            parent[i] = -1;
        unsigned queue[nodes], head = 0, tail = 0;
        queue[tail++] = source;
        parent[source] = int(source);
        while (head != tail && parent[sink] < 0) {
            const auto node = queue[head++];
            for (unsigned next = 0; next < size; ++next)
                if (residual_[node][next] && parent[next] < 0) {
                    parent[next] = int(node);
                    queue[tail++] = next;
                }
        }
        if (parent[sink] < 0)
            break;
        auto amount = UINT64_MAX;
        for (unsigned node = sink; node != source; node = unsigned(parent[node])) {
            const auto available = residual_[unsigned(parent[node])][node];
            if (available < amount)
                amount = available;
        }
        for (unsigned node = sink; node != source; node = unsigned(parent[node])) {
            const auto previous = unsigned(parent[node]);
            residual_[previous][node] -= amount;
            residual_[node][previous] += amount;
        }
        flow += amount;
    }
    // Complement of reverse reachability gives the largest minimum source cut.
    bool reached[nodes]{};
    unsigned queue[nodes], head = 0, tail = 0;
    reached[sink] = true;
    queue[tail++] = sink;
    while (head != tail) {
        const auto node = queue[head++];
        for (unsigned previous = 0; previous < size; ++previous)
            if (!reached[previous] && residual_[previous][node]) {
                reached[previous] = true;
                queue[tail++] = previous;
            }
    }
    tasks = 0;
    processors = 0;
    for (unsigned i = 0; i < count; ++i)
        if (!reached[i])
            tasks |= members[i];
    for (unsigned cpu = 0; cpu < cpu_count; ++cpu)
        if (!reached[count + cpu])
            ++processors;
    return flow;
}

bool SharedRates::solve(const uint32_t* weights, const uint64_t* masks, unsigned count,
                        uint64_t cpus, uint64_t* rates) {
    if (!cpus || (cpus >> max_cpus) || count > max_tasks)
        return false;
    for (unsigned i = 0; i < count; ++i)
        if (!weights[i] || weights[i] > 65536 || !masks[i] || (masks[i] & ~cpus))
            return false;
    for (unsigned i = 0; i < count; ++i)
        rates[i] = 0;
    uint64_t active = count == 64 ? UINT64_MAX : (1ull << count) - 1;
    // Identical/disjoint affinity groups need only weighted water filling. This
    // covers unrestricted domains and independent pinned queues without flows.
    bool disjoint = true;
    for (unsigned i = 0; i < count && disjoint; ++i)
        for (unsigned j = 0; j < i; ++j)
            if (masks[i] != masks[j] && (masks[i] & masks[j])) {
                disjoint = false;
                break;
            }
    if (disjoint) {
        while (active) {
            const auto first = unsigned(__builtin_ctzll(active));
            uint64_t group = 0, weight = 0;
            for (unsigned i = 0; i < count; ++i)
                if ((active & (1ull << i)) && masks[i] == masks[first]) {
                    group |= 1ull << i;
                    weight += weights[i];
                }
            unsigned capacity = unsigned(__builtin_popcountll(masks[first]));
            while (group) {
                uint64_t capped = 0;
                for (unsigned i = 0; i < count; ++i)
                    if ((group & (1ull << i)) && uint64_t(capacity) * weights[i] >= weight)
                        capped |= 1ull << i;
                if (!capped) {
                    for (unsigned i = 0; i < count; ++i)
                        if (group & (1ull << i))
                            rates[i] = uint64_t(capacity) * scale * weights[i] / weight;
                    active &= ~group;
                    break;
                }
                for (unsigned i = 0; i < count; ++i)
                    if (capped & (1ull << i)) {
                        rates[i] = scale;
                        --capacity;
                        weight -= weights[i];
                    }
                group &= ~capped;
                active &= ~capped;
            }
        }
        return true;
    }
    while (active) {
        // Level has 16 fractional bits beyond the rate unit. Products fit u64:
        // capacity <= 16, rate scale 2^32, weight <= 2^16, members <= 64.
        uint64_t delta = UINT64_MAX, frozen = 0;
        for (unsigned i = 0; i < count; ++i)
            if (active & (1ull << i)) {
                const auto cap = ((scale - rates[i]) << 16) / weights[i];
                if (cap < delta) {
                    delta = cap;
                    frozen = 1ull << i;
                } else if (cap == delta) {
                    frozen |= 1ull << i;
                }
            }
        uint64_t demands[max_tasks];
        bool feasible = false;
        for (unsigned refinement = 0; refinement <= count + max_cpus; ++refinement) {
            uint64_t total = 0;
            for (unsigned i = 0; i < count; ++i) {
                demands[i] = rates[i] + ((active & (1ull << i)) ? (delta * weights[i]) >> 16 : 0);
                total += demands[i];
            }
            uint64_t members;
            unsigned processors;
            if (cut(demands, masks, count, cpus, members, processors) == total) {
                feasible = true;
                break;
            }
            uint64_t weight = 0, used = 0;
            for (unsigned i = 0; i < count; ++i)
                if (members & (1ull << i)) {
                    used += rates[i];
                    if (active & (1ull << i))
                        weight += weights[i];
                }
            if (!weight || used > uint64_t(processors) * scale)
                return false;
            const auto smaller = ((uint64_t(processors) * scale - used) << 16) / weight;
            if (smaller >= delta)
                return false;
            delta = smaller;
            frozen = members & active;
        }
        if (!feasible || !frozen)
            return false;
        for (unsigned i = 0; i < count; ++i) {
            if (!demands[i] || demands[i] > scale)
                return false;
            rates[i] = demands[i];
        }
        active &= ~frozen;
    }
    return true;
}
}
