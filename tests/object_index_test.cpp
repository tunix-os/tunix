// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/object_index.hpp>
#include <cassert>
#include <set>
#include <vector>
#include <cstdio>

int main() {
    kernel::ObjectIndex index;
    std::vector<kernel::ObjectNode> nodes(65536);
    std::set<uint64_t> expected;
    uint64_t random = 1;
    for (unsigned step = 0; step < 300000; ++step) {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        const auto key = random % nodes.size();
        auto& node = nodes[key];
        if (random & (1ull << 32)) {
            const bool inserted = expected.insert(key).second;
            assert(index.insert(node, key, &node) == inserted);
        } else if (expected.erase(key)) {
            assert(index.remove(node));
            assert(!index.remove(node));
        }
        assert(index.count() == expected.size());
        const auto next = expected.lower_bound(key);
        const auto* actual = index.lower_bound(key);
        assert((next == expected.end()) == !actual);
        if (actual)
            assert(actual->key == *next && actual->object == &nodes[*next]);
    }
    for (auto key : expected)
        assert(index.remove(nodes[key]));
    for (unsigned key = 0; key < nodes.size(); ++key)
        assert(index.insert(nodes[key], key, &nodes[key]));
    for (const auto& node : nodes) {
        const auto a = node.left ? node.left->height : 0;
        const auto b = node.right ? node.right->height : 0;
        assert(node.height == 1 + (a > b ? a : b));
        assert(int(a) - int(b) >= -1 && int(a) - int(b) <= 1);
    }
    for (unsigned key = 0; key < nodes.size(); ++key)
        assert(index.remove(nodes[key]));
    assert(!index.count());
    std::puts("object index: randomized membership, stable nodes and 65536 ordered keys passed");
}
