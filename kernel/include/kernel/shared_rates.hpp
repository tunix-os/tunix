// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>
#include <kernel/owned_array.hpp>

namespace kernel::sched {
struct SharedTask;

// Quantized weighted max-min affinity allocation. Flow/traversal scratch belongs
// to the domain. No allocation, recursion, floating point or CPU-subset scan.
class SharedRates {
public:
    static constexpr uint64_t scale = 1ull << 32;

    struct Workspace {
        struct Group {
            unsigned representative;
            uint64_t remaining, demand;
        };

        struct Processor {
            unsigned id;
            uint64_t capacity;
        };

        struct Vertex {
            int parent;
            unsigned queued;
            bool reached;
        };

        struct Member {
            uint64_t demand;
            unsigned group;
            bool active, freeze;
        };

        OwnedArray<Member> members;
        OwnedArray<uint32_t> weights;
        OwnedArray<uint64_t> masks, rates;
        OwnedArray<SharedTask*> order;
        OwnedArray<Group> groups;
        OwnedArray<Processor> processors;
        OwnedArray<Vertex> vertices;
        OwnedArray<uint64_t> flow;

        // Prepare outside the domain lock. Two CPUs admit only three distinct
        // nonempty affinity sets, even when hundreds of tasks share the LLC.
        bool prepare(unsigned cpus, unsigned tasks);
    };
#if __STDC_HOSTED__
    static constexpr unsigned fixture_tasks = 128;

    SharedRates() {
        if (host_workspace_.prepare(64, fixture_tasks))
            provide(host_workspace_);
    }
#endif
    void provide(Workspace& workspace) {
        workspace_ = &workspace;
    }

    Workspace* workspace() const {
        return workspace_;
    }

    bool solve(const uint32_t* weights, const uint64_t* masks, unsigned count, uint64_t cpus,
               uint64_t* rates);

    /// Each task has one row of words in the domain's CPU numbering.
    bool solve(const uint32_t* weights, const uint64_t* masks, unsigned count, const uint64_t* cpus,
               unsigned words, uint64_t* rates);

#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    uint64_t flows() const {
        return flows_;
    }
#endif

private:
    Workspace* workspace_ = nullptr;
#if __STDC_HOSTED__
    Workspace host_workspace_;
#endif
#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    uint64_t flows_ = 0;
#endif
    uint64_t cut(const uint64_t* masks, unsigned count, const uint64_t* cpus, unsigned words,
                 unsigned& processors);
};
}
