#include <kernel/shared_rates.hpp>

namespace kernel::sched {
uint64_t SharedRates::cut(const uint64_t* demands, const uint64_t* masks, unsigned members_count,
                          uint64_t cpus, TaskMask& tasks, unsigned& processors) {
#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    ++flows_;
#endif
    // Keep flow and traversal scratch in the domain, including the temporary
    // vectors: this path also runs on smaller boot/idle stacks. Structural edges
    // need no matrix storage. Only initialized groups/vertices are read.
    auto& grouped_masks = workspace_->grouped_masks;
    auto& remaining = workspace_->remaining;
    auto& original = workspace_->original;
    auto& members = workspace_->members;
    unsigned count = 0;
    for (unsigned i = 0; i < members_count; ++i) {
        unsigned group = 0;
        while (group < count && grouped_masks[group] != masks[i])
            ++group;
        if (group == count) {
            grouped_masks[count++] = masks[i];
            remaining[group] = 0;
            members[group] = 0;
        }
        remaining[group] += demands[i];
        members[group] |= task_bit(i);
    }
    auto& cpu_ids = workspace_->cpu_ids;
    unsigned cpu_count = 0;
    for (auto mask = cpus; mask; mask &= mask - 1)
        cpu_ids[cpu_count++] = unsigned(__builtin_ctzll(mask));
    auto& capacity = workspace_->capacity;
    for (unsigned i = 0; i < cpu_count; ++i)
        capacity[i] = scale;
    auto& flow = workspace_->flow;
    for (unsigned i = 0; i < count; ++i) {
        original[i] = remaining[i];
        for (unsigned cpu = 0; cpu < cpu_count; ++cpu)
            flow[i][cpu] = 0;
    }
    const unsigned source = count + cpu_count, sink = source + 1, size = sink + 1;
    const auto residual = [&](unsigned from, unsigned to) -> uint64_t {
        if (from == source)
            return to < count ? remaining[to] : 0;
        if (to == source)
            return from < count ? original[from] - remaining[from] : 0;
        if (from == sink)
            return to >= count && to < source ? scale - capacity[to - count] : 0;
        if (to == sink)
            return from >= count && from < source ? capacity[from - count] : 0;
        if (from < count && to >= count)
            return (grouped_masks[from] & (1ull << cpu_ids[to - count])) ? UINT64_MAX : 0;
        if (from >= count && to < count)
            return flow[to][from - count];
        return 0;
    };
    uint64_t total = 0;
    for (;;) {
        auto& parent = workspace_->parent;
        for (unsigned i = 0; i < size; ++i)
            parent[i] = -1;
        auto& queue = workspace_->queue;
        unsigned head = 0, tail = 0;
        queue[tail++] = source;
        parent[source] = int(source);
        while (head != tail && parent[sink] < 0) {
            const auto node = queue[head++];
            for (unsigned next = 0; next < size; ++next)
                if (parent[next] < 0 && residual(node, next)) {
                    parent[next] = int(node);
                    queue[tail++] = next;
                }
        }
        if (parent[sink] < 0)
            break;
        auto amount = UINT64_MAX;
        for (unsigned node = sink; node != source; node = unsigned(parent[node])) {
            const auto available = residual(unsigned(parent[node]), node);
            if (available < amount)
                amount = available;
        }
        for (unsigned node = sink; node != source; node = unsigned(parent[node])) {
            const auto previous = unsigned(parent[node]);
            if (previous == source)
                remaining[node] -= amount;
            else if (node == source)
                remaining[previous] += amount;
            else if (node == sink)
                capacity[previous - count] -= amount;
            else if (previous == sink)
                capacity[node - count] += amount;
            else if (previous < count)
                flow[previous][node - count] += amount;
            else
                flow[node][previous - count] -= amount;
        }
        total += amount;
    }
    // Reverse residual reachability gives the largest minimum source cut.
    auto& reached = workspace_->reached;
    for (unsigned i = 0; i < size; ++i)
        reached[i] = false;
    auto& queue = workspace_->queue;
    unsigned head = 0, tail = 0;
    reached[sink] = true;
    queue[tail++] = sink;
    while (head != tail) {
        const auto node = queue[head++];
        for (unsigned previous = 0; previous < size; ++previous)
            if (!reached[previous] && residual(previous, node)) {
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
    return total;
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
    TaskMask active = task_bits(count);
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
            const auto first = task_first(active);
            TaskMask group = 0;
            uint64_t weight = 0;
            for (unsigned i = 0; i < count; ++i)
                if ((active & (task_bit(i))) && masks[i] == masks[first]) {
                    group |= task_bit(i);
                    weight += weights[i];
                }
            unsigned capacity = unsigned(__builtin_popcountll(masks[first]));
            while (group) {
                TaskMask capped = 0;
                for (unsigned i = 0; i < count; ++i)
                    if ((group & (task_bit(i))) && uint64_t(capacity) * weights[i] >= weight)
                        capped |= task_bit(i);
                if (!capped) {
                    for (unsigned i = 0; i < count; ++i)
                        if (group & (task_bit(i)))
                            rates[i] = uint64_t(capacity) * scale * weights[i] / weight;
                    active &= ~group;
                    break;
                }
                for (unsigned i = 0; i < count; ++i)
                    if (capped & (task_bit(i))) {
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
    if (!workspace_)
        return false;
    while (active) {
        // Level has 16 fractional bits beyond the rate unit. Products fit u64:
        // capacity <= 32, rate scale 2^32, weight <= 2^16, members <= 128.
        uint64_t delta = UINT64_MAX;
        TaskMask frozen = 0;
        for (unsigned i = 0; i < count; ++i)
            if (active & (task_bit(i))) {
                const auto cap = ((scale - rates[i]) << 16) / weights[i];
                if (cap < delta) {
                    delta = cap;
                    frozen = task_bit(i);
                } else if (cap == delta) {
                    frozen |= task_bit(i);
                }
            }
        uint64_t demands[max_tasks];
        bool feasible = false;
        for (unsigned refinement = 0; refinement <= count + max_cpus; ++refinement) {
            uint64_t total = 0;
            for (unsigned i = 0; i < count; ++i) {
                demands[i] = rates[i] + ((active & (task_bit(i))) ? (delta * weights[i]) >> 16 : 0);
                total += demands[i];
            }
            TaskMask members;
            unsigned processors;
            if (cut(demands, masks, count, cpus, members, processors) == total) {
                feasible = true;
                break;
            }
            uint64_t weight = 0, used = 0;
            for (unsigned i = 0; i < count; ++i)
                if (members & (task_bit(i))) {
                    used += rates[i];
                    if (active & (task_bit(i)))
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
