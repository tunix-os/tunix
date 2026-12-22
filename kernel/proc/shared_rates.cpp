// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/shared_rates.hpp>

namespace kernel::sched {
namespace {
bool same_mask(const uint64_t* a, const uint64_t* b, unsigned words) {
    for (unsigned w = 0; w < words; ++w)
        if (a[w] != b[w])
            return false;
    return true;
}

// Both callers bound the quotient by the available water level. The dividend
// can exceed 64 bits on large domains even when the final rate fits easily.
uint64_t scaled_ratio(uint64_t value, unsigned shift, uint64_t divisor) {
    const uint64_t high = value >> (64 - shift), low = value << shift;
    uint64_t quotient, remainder;
    asm("divq %4" : "=a"(quotient), "=d"(remainder) : "0"(low), "1"(high), "rm"(divisor) : "cc");
    return quotient;
}
}

bool SharedRates::Workspace::prepare(unsigned cpus, unsigned tasks) {
    if (!tasks || !cpus || flow.size)
        return false;
    size_t rows = tasks;
    if (cpus < sizeof(size_t) * 8) {
        const size_t sets = (size_t(1) << cpus) - 1;
        if (sets < rows)
            rows = sets;
    }
    const size_t words = 1 + (size_t(cpus) - 1) / 64;
    Workspace prepared;
    if (rows + cpus + 2 > INT32_MAX || !prepared.members.allocate(tasks) ||
        !prepared.weights.allocate(tasks) || !prepared.masks.allocate(size_t(tasks) * words) ||
        !prepared.rates.allocate(tasks) || !prepared.order.allocate(tasks) ||
        !prepared.groups.allocate(rows) || !prepared.processors.allocate(cpus) ||
        !prepared.vertices.allocate(rows + cpus + 2) || !prepared.flow.allocate(rows * cpus))
        return false;
    *this = static_cast<Workspace&&>(prepared);
    return true;
}

uint64_t SharedRates::cut(const uint64_t* masks, unsigned members_count, const uint64_t* cpus,
                          unsigned words, unsigned& processors) {
#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    ++flows_;
#endif
    // Keep flow and traversal scratch in the domain, including the temporary
    // vectors: this path also runs on smaller boot/idle stacks. Structural edges
    // need no matrix storage. Only initialized groups/vertices are read.
    auto& groups = workspace_->groups;
    unsigned count = 0;
    for (unsigned i = 0; i < members_count; ++i) {
        unsigned group = 0;
        while (group < count && !same_mask(masks + size_t(groups[group].representative) * words,
                                           masks + size_t(i) * words, words))
            ++group;
        if (group == count) {
            groups[count++].representative = i;
            groups[group].remaining = 0;
        }
        auto& member = workspace_->members[i];
        groups[group].remaining += member.demand;
        member.group = group;
    }
    auto& cpulist = workspace_->processors;
    unsigned cpu_count = 0;
    for (unsigned w = 0; w < words; ++w)
        for (auto mask = cpus[w]; mask; mask &= mask - 1)
            cpulist[cpu_count++].id = w * 64 + unsigned(__builtin_ctzll(mask));
    for (unsigned i = 0; i < cpu_count; ++i)
        cpulist[i].capacity = scale;
    const auto flow = [&](unsigned group, unsigned processor) -> uint64_t& {
        return workspace_->flow[size_t(group) * cpu_count + processor];
    };
    for (unsigned i = 0; i < count; ++i) {
        groups[i].demand = groups[i].remaining;
        for (unsigned cpu = 0; cpu < cpu_count; ++cpu)
            flow(i, cpu) = 0;
    }
    const unsigned source = count + cpu_count, sink = source + 1, size = sink + 1;
    const auto residual = [&](unsigned from, unsigned to) -> uint64_t {
        if (from == source)
            return to < count ? groups[to].remaining : 0;
        if (to == source)
            return from < count ? groups[from].demand - groups[from].remaining : 0;
        if (from == sink)
            return to >= count && to < source ? scale - cpulist[to - count].capacity : 0;
        if (to == sink)
            return from >= count && from < source ? cpulist[from - count].capacity : 0;
        if (from < count && to >= count) {
            const unsigned id = cpulist[to - count].id;
            const auto* row = masks + size_t(groups[from].representative) * words;
            return row[id / 64] & (1ull << (id % 64)) ? UINT64_MAX : 0;
        }
        if (from >= count && to < count)
            return flow(to, from - count);
        return 0;
    };
    auto& vertices = workspace_->vertices;
    uint64_t total = 0;
    for (;;) {
        for (unsigned i = 0; i < size; ++i)
            vertices[i].parent = -1;
        unsigned head = 0, tail = 0;
        vertices[tail++].queued = source;
        vertices[source].parent = int(source);
        while (head != tail && vertices[sink].parent < 0) {
            const auto node = vertices[head++].queued;
            for (unsigned next = 0; next < size; ++next)
                if (vertices[next].parent < 0 && residual(node, next)) {
                    vertices[next].parent = int(node);
                    vertices[tail++].queued = next;
                }
        }
        if (vertices[sink].parent < 0)
            break;
        auto amount = UINT64_MAX;
        for (unsigned node = sink; node != source; node = unsigned(vertices[node].parent)) {
            const auto available = residual(unsigned(vertices[node].parent), node);
            if (available < amount)
                amount = available;
        }
        for (unsigned node = sink; node != source; node = unsigned(vertices[node].parent)) {
            const auto previous = unsigned(vertices[node].parent);
            if (previous == source)
                groups[node].remaining -= amount;
            else if (node == source)
                groups[previous].remaining += amount;
            else if (node == sink)
                cpulist[previous - count].capacity -= amount;
            else if (previous == sink)
                cpulist[node - count].capacity += amount;
            else if (previous < count)
                flow(previous, node - count) += amount;
            else
                flow(node, previous - count) -= amount;
        }
        total += amount;
    }
    // Reverse residual reachability gives the largest minimum source cut.
    for (unsigned i = 0; i < size; ++i)
        vertices[i].reached = false;
    unsigned head = 0, tail = 0;
    vertices[sink].reached = true;
    vertices[tail++].queued = sink;
    while (head != tail) {
        const auto node = vertices[head++].queued;
        for (unsigned previous = 0; previous < size; ++previous)
            if (!vertices[previous].reached && residual(previous, node)) {
                vertices[previous].reached = true;
                vertices[tail++].queued = previous;
            }
    }
    processors = 0;
    for (unsigned cpu = 0; cpu < cpu_count; ++cpu)
        if (!vertices[count + cpu].reached)
            ++processors;
    return total;
}

bool SharedRates::solve(const uint32_t* weights, const uint64_t* masks, unsigned count,
                        uint64_t cpus, uint64_t* rates) {
    return solve(weights, masks, count, &cpus, 1, rates);
}

bool SharedRates::solve(const uint32_t* weights, const uint64_t* masks, unsigned count,
                        const uint64_t* cpus, unsigned words, uint64_t* rates) {
    if (!words || words > UINT32_MAX / 64 || (workspace_ && count > workspace_->members.size))
        return false;
    const auto row = [&](unsigned i) { return masks + size_t(i) * words; };
    const auto equal = [&](unsigned i, unsigned j) { return same_mask(row(i), row(j), words); };
    const auto population = [&](const uint64_t* bits) {
        unsigned n = 0;
        for (unsigned w = 0; w < words; ++w)
            n += __builtin_popcountll(bits[w]);
        return n;
    };
    const unsigned processors_in_domain = population(cpus);
    if (!processors_in_domain)
        return false;
    for (unsigned i = 0; i < count; ++i) {
        if (!weights[i] || weights[i] > 65536 || !population(row(i)))
            return false;
        for (unsigned w = 0; w < words; ++w)
            if (row(i)[w] & ~cpus[w])
                return false;
    }
    for (unsigned i = 0; i < count; ++i)
        rates[i] = 0;
    // Identical/disjoint affinity groups need only weighted water filling. This
    // covers unrestricted domains and independent pinned queues without flows.
    unsigned first_different = 1;
    while (first_different < count && equal(first_different, 0))
        ++first_different;
    bool disjoint = true;
    for (unsigned i = first_different; i < count && disjoint; ++i)
        for (unsigned j = 0; j < i; ++j)
            if (!equal(i, j))
                for (unsigned w = 0; w < words; ++w)
                    if (row(i)[w] & row(j)[w]) {
                        disjoint = false;
                        break;
                    }
    if (disjoint) {
        for (unsigned first = 0; first < count; ++first) {
            if (rates[first])
                continue;
            uint64_t weight = 0;
            for (unsigned i = first; i < count; ++i)
                if (equal(i, first))
                    weight += weights[i];
            unsigned capacity = population(row(first));
            while (weight) {
                // Test every cap against the same water level before reducing
                // the residual weight and capacity for the next pass.
                unsigned capped = 0;
                uint64_t capped_weight = 0;
                for (unsigned i = first; i < count; ++i)
                    if (!rates[i] && equal(i, first) && uint64_t(capacity) * weights[i] >= weight) {
                        rates[i] = scale;
                        ++capped;
                        capped_weight += weights[i];
                    }
                if (!capped) {
                    for (unsigned i = first; i < count; ++i)
                        if (!rates[i] && equal(i, first)) {
                            rates[i] = scaled_ratio(uint64_t(capacity) * weights[i], 32, weight);
                            if (!rates[i])
                                return false;
                        }
                    break;
                }
                capacity -= capped;
                weight -= capped_weight;
            }
        }
        return true;
    }
    if (!workspace_ || processors_in_domain > workspace_->processors.size)
        return false;
    auto& members = workspace_->members;
    for (unsigned i = 0; i < count; ++i)
        members[i].active = true;
    unsigned active = count;
    while (active) {
        uint64_t delta = UINT64_MAX;
        for (unsigned i = 0; i < count; ++i)
            if (members[i].active) {
                const auto cap = ((scale - rates[i]) << 16) / weights[i];
                if (cap < delta)
                    delta = cap;
            }
        for (unsigned i = 0; i < count; ++i)
            members[i].freeze =
                members[i].active && ((scale - rates[i]) << 16) / weights[i] == delta;
        bool feasible = false;
        for (size_t refinement = 0; refinement <= size_t(count) + processors_in_domain;
             ++refinement) {
            uint64_t total = 0;
            for (unsigned i = 0; i < count; ++i) {
                members[i].demand = rates[i] + (members[i].active ? (delta * weights[i]) >> 16 : 0);
                total += members[i].demand;
            }
            unsigned processors;
            if (cut(masks, count, cpus, words, processors) == total) {
                feasible = true;
                break;
            }
            uint64_t weight = 0, used = 0;
            for (unsigned i = 0; i < count; ++i) {
                auto& member = members[i];
                const bool in_cut = !workspace_->vertices[member.group].reached;
                member.freeze = in_cut && member.active;
                if (in_cut)
                    used += rates[i];
                if (member.freeze)
                    weight += weights[i];
            }
            if (!weight || used > uint64_t(processors) * scale)
                return false;
            const auto smaller = scaled_ratio(uint64_t(processors) * scale - used, 16, weight);
            if (smaller >= delta)
                return false;
            delta = smaller;
        }
        if (!feasible)
            return false;
        const unsigned previous = active;
        for (unsigned i = 0; i < count; ++i) {
            auto& member = members[i];
            if (!member.demand || member.demand > scale)
                return false;
            rates[i] = member.demand;
            if (member.freeze) {
                member.active = false;
                --active;
            }
        }
        if (active == previous)
            return false;
    }
    return true;
}
}
