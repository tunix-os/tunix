// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_queue.hpp>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <random>
#include <tuple>
#include <vector>

using namespace kernel::sched;

auto key(const FairNode& node) {
    return std::pair(node.deadline_value(), node.identity);
}

struct Bounds {
    unsigned height;
    size_t count;
    int64_t minimum;
};

Bounds inspect(const FairNode* node, std::vector<const FairNode*>& order) {
    if (!node)
        return {0, 0, INT64_MAX};
    auto left = inspect(node->left, order);
    assert(node->queued());
    order.push_back(node);
    auto right = inspect(node->right, order);
    assert(std::abs(int(left.height) - int(right.height)) <= 1);
    assert(node->height == 1 + std::max(left.height, right.height));
    const auto minimum = std::min({node->runtime_value(), left.minimum, right.minimum});
    assert(node->minimum_value() == minimum);
    return {node->height, 1 + left.count + right.count, minimum};
}

void check(const FairQueue& queue) {
    std::vector<const FairNode*> order;
    const auto stats = inspect(queue.root(), order);
    assert(stats.count == queue.count());
    for (size_t i = 1; i < order.size(); ++i)
        assert(key(*order[i - 1]) < key(*order[i]));
}

// Batch snapshots from the independent rational model. Coordinates are order
// compressed by the caller, retaining equality and eligibility exactly.
int oracle() {
    size_t count;
    int64_t limit;
    while (std::cin >> count >> limit) {
        if (count > 4096)
            return 2;
        std::vector<FairNode> nodes(count);
        FairQueue queue;
        for (auto& node : nodes) {
            if (!(std::cin >> node.identity >> node.deadline >> node.runtime) ||
                !queue.insert(node))
                return 2;
        }
        const auto* selected = queue.eligible(limit);
        std::cout << (selected ? selected->identity : 0) << '\n';
        for (auto& node : nodes)
            assert(queue.remove(node));
    }
    return std::cin.eof() ? 0 : 2;
}

int main(int argc, char** argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--oracle"))
        return oracle();
    FairQueue queue, other;
    std::vector<FairNode> nodes(2048);
    std::mt19937_64 random(0x29d4ee);
    for (size_t i = 0; i < nodes.size(); ++i)
        nodes[i].identity = i + 1;
    for (unsigned iteration = 0; iteration < 20000; ++iteration) {
        auto& node = nodes[random() % nodes.size()];
        if (node.queued()) {
            assert(!other.remove(node));
            assert(!other.insert(node));
            assert(queue.remove(node));
            assert(!queue.remove(node));
        } else {
            node.deadline = int64_t(random() % 101) - 50;
            node.runtime = int64_t(random() % 10001) - 5000;
            assert(queue.insert(node));
            assert(!queue.insert(node));
        }
        const auto limit = int64_t(random() % 12001) - 6000;
        FairNode* expected = nullptr;
        bool found = false;
        int64_t minimum = 0;
        FairNode boundary;
        boundary.deadline = int64_t(random() % 121) - 60;
        boundary.identity = random() % 2049;
        for (auto& candidate : nodes) {
            if (!candidate.queued())
                continue;
            if (candidate.runtime_value() <= limit &&
                (!expected || key(candidate) < key(*expected)))
                expected = &candidate;
            if (key(candidate) < key(boundary)) {
                minimum = found ? std::min(minimum, candidate.runtime_value())
                                : candidate.runtime_value();
                found = true;
            }
        }
        size_t visited;
        assert(queue.eligible(limit, &visited) == expected);
        assert(visited <= (queue.root() ? queue.root()->height : 0));
        int64_t actual;
        assert(queue.runtime_before(boundary, actual, &visited) == found);
        assert(!found || actual == minimum);
        assert(visited <= (queue.root() ? queue.root()->height : 0));
        if (!(iteration % 128))
            check(queue);
    }
    for (auto& node : nodes)
        if (node.queued())
            assert(queue.remove(node));
    assert(queue.count() == 0 && !queue.eligible(INT64_MAX));

    for (size_t i = 0; i < 64; ++i) {
        nodes[i].deadline = int64_t(i) - 32;
        nodes[i].runtime = int64_t(i) - 48;
        assert(queue.insert(nodes[i]));
    }
    const auto selected = queue.eligible(-16);
    assert(queue.translate(1000000));
    assert(queue.eligible(-1000016) == selected);
    check(queue);
    assert(queue.translate(-1000000));
    for (size_t i = 0; i < 64; ++i) {
        assert(nodes[i].deadline_value() == int64_t(i) - 32);
        assert(nodes[i].runtime_value() == int64_t(i) - 48);
        assert(queue.remove(nodes[i]));
    }

    // Ordered insertion and reverse removal exercise balancing without random
    // luck. Extremal signed keys must compare without subtraction or wraparound.
    std::vector<FairNode> ordered(8192);
    for (size_t i = 0; i < ordered.size(); ++i) {
        ordered[i].identity = i + 1;
        ordered[i].deadline = i ? int64_t(i) : INT64_MIN;
        ordered[i].runtime = i + 1 == ordered.size() ? INT64_MIN : INT64_MAX;
        assert(queue.insert(ordered[i]));
    }
    check(queue);
    size_t visited;
    assert(queue.eligible(INT64_MIN, &visited) == &ordered.back());
    assert(visited <= queue.root()->height);
    assert(!queue.translate(1) && !queue.translate(-1));
    assert(ordered.front().deadline == INT64_MIN && ordered.back().runtime == INT64_MIN);
    assert(ordered.front().runtime == INT64_MAX);
    check(queue);
    FairNode duplicate;
    duplicate.deadline = ordered[3].deadline_value();
    duplicate.identity = ordered[3].identity;
    assert(!queue.insert(duplicate) && !duplicate.queued());
    for (size_t i = ordered.size(); i; --i)
        assert(queue.remove(ordered[i - 1]));
    check(queue);
    puts("Fair queue: randomized oracle, AVL invariants, eligibility and prefix bounds passed");
}
