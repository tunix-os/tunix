// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/mount_propagation.hpp>
#include <kernel/debug.hpp>
#include <tunix/abi.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace kernel::debug {
[[noreturn]] void panic(const char*, const char*) {
    std::abort();
}
}

using kernel::vfs::PropagationGraph;

int main() {
    PropagationGraph graph;
    PropagationGraph::State upstream_state, downstream_state, leaf_state, replacement_state;
    uint64_t upstream = 0, downstream = 0, leaf = 0;
    assert(!graph.create(upstream_state, true, 0, upstream) && !graph.join(upstream) &&
           !graph.join(upstream));
    assert(!graph.create(downstream_state, true, upstream, downstream) && !graph.join(downstream));
    assert(!graph.create(leaf_state, false, downstream, leaf) && !graph.join(leaf));
    assert(graph.join(leaf) == -TU_ENOSPC);
    assert(graph.receives(leaf, upstream) && graph.receives(leaf, downstream));
    assert(!graph.receives(upstream, leaf) && !graph.receives(downstream, leaf));
    graph.release(upstream);
    graph.release(downstream);
    graph.release(leaf);
    graph.leave(upstream);
    graph.leave(upstream);
    assert(graph.get(upstream) && !graph.get(upstream)->members);
    graph.leave(downstream);
    assert(graph.get(downstream) && graph.receives(leaf, upstream));
    graph.leave(leaf);
    assert(!graph.size() && graph.take_retired() == &upstream_state);
    uint64_t replacement = 0;
    assert(!graph.create(replacement_state, true, 0, replacement) && replacement != upstream);
    assert(!graph.get(upstream) && !graph.receives(replacement, upstream));
    constexpr unsigned population = 4096;
    for (unsigned i = 0; i < population; ++i)
        assert(!graph.join(replacement));
    assert(graph.get(replacement)->members == population);
    for (unsigned i = 0; i < population; ++i)
        graph.leave(replacement);
    graph.release(replacement);
    assert(graph.take_retired() == &replacement_state);
    std::vector<PropagationGraph::State> storage(population);
    std::vector<uint64_t> chain(population);
    for (unsigned i = 0; i < population; ++i) {
        assert(!graph.create(storage[i], false, i ? chain[i - 1] : 0, chain[i]));
        if (i)
            graph.release(chain[i - 1]);
    }
    assert(graph.size() == population && graph.receives(chain.back(), chain.front()));
    graph.release(chain.back());
    assert(!graph.size());
    unsigned retired = 0;
    for (auto* group = graph.take_retired(); group; group = group->retired_next) {
        assert(group == &storage[retired] && group->id == chain[retired]);
        ++retired;
    }
    assert(retired == population);
    puts("PASS: propagation direction, stale tokens, 4096 members and 4096-group retirement");
}
