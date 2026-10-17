#pragma once
#include <stdint.h>
#include <stddef.h>
#include <kernel/task_mask.hpp>

namespace kernel::sched {
// Quantized weighted max-min affinity allocation. Flow/traversal scratch belongs
// to the domain. No allocation, recursion, floating point or CPU-subset scan.
class SharedRates {
public:
    static constexpr unsigned max_tasks = 128, max_cpus = 32;
    static constexpr uint64_t scale = 1ull << 32;

    struct Workspace {
        uint64_t flow[max_tasks][max_cpus]{};
        uint64_t grouped_masks[max_tasks], remaining[max_tasks], original[max_tasks];
        TaskMask members[max_tasks];
        unsigned cpu_ids[max_cpus];
        uint64_t capacity[max_cpus];
        int parent[max_tasks + max_cpus + 2];
        unsigned queue[max_tasks + max_cpus + 2];
        bool reached[max_tasks + max_cpus + 2];
    };
#if __STDC_HOSTED__
    SharedRates() : workspace_(&host_workspace_) {}
#endif
    void provide(Workspace& workspace) {
        workspace_ = &workspace;
    }

    bool solve(const uint32_t* weights, const uint64_t* masks, unsigned count, uint64_t cpus,
               uint64_t* rates);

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
    uint64_t cut(const uint64_t* demands, const uint64_t* masks, unsigned count, uint64_t cpus,
                 TaskMask& tasks, unsigned& processors);
};
}
