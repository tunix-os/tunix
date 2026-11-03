#include <kernel/mount_propagation.hpp>
#include <kernel/debug.hpp>
#include <tunix/abi.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>

namespace kernel::debug {
[[noreturn]] void panic(const char*, const char*) {
    std::abort();
}
}

using kernel::vfs::PropagationGraph;

int main() {
    PropagationGraph graph;
    uint64_t upstream = 0, downstream = 0, leaf = 0;
    assert(!graph.create(true, 0, upstream) && !graph.join(upstream) && !graph.join(upstream));
    assert(!graph.create(true, upstream, downstream) && !graph.join(downstream));
    assert(!graph.create(false, downstream, leaf) && !graph.join(leaf));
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
    assert(!graph.size());
    uint64_t replacement = 0;
    assert(!graph.create(false, 0, replacement) && replacement != upstream);
    assert(!graph.get(upstream) && !graph.receives(replacement, upstream));
    graph.release(replacement);
    uint64_t chain[PropagationGraph::capacity]{};
    for (unsigned i = 0; i < PropagationGraph::capacity; ++i) {
        assert(!graph.create(false, i ? chain[i - 1] : 0, chain[i]));
        if (i)
            graph.release(chain[i - 1]);
    }
    uint64_t excess = 0;
    assert(graph.create(false, 0, excess) == -TU_ENOSPC && !excess);
    assert(graph.receives(chain[PropagationGraph::capacity - 1], chain[0]));
    graph.release(chain[PropagationGraph::capacity - 1]);
    assert(!graph.size());
    puts(
        "PASS: shared/slave direction, master retention, stale tokens and bounded chain reclamation");
}
