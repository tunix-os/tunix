#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::sched {
// Quantized weighted max-min affinity allocation. Storage belongs to the domain,
// never the IRQ stack. No allocation, recursion, floating point or CPU-subset scan.
class SharedRates {
public:
    static constexpr unsigned max_tasks = 64, max_cpus = 16;
    static constexpr uint64_t scale = 1ull << 32;
    bool solve(const uint32_t* weights, const uint64_t* masks, unsigned count, uint64_t cpus,
               uint64_t* rates);

#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    uint64_t flows() const {
        return flows_;
    }
#endif

private:
    static constexpr unsigned nodes = max_tasks + max_cpus + 2;
    uint64_t residual_[nodes][nodes]{};
#if __STDC_HOSTED__ || TUNIX_PERF_TESTS
    uint64_t flows_ = 0;
#endif
    uint64_t cut(const uint64_t* demands, const uint64_t* masks, unsigned count, uint64_t cpus,
                 uint64_t& tasks, unsigned& processors);
};
}
