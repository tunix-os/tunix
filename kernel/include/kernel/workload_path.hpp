#pragma once
#include <stdint.h>

namespace kernel::sched {

/// Immutable IDs from the user, login, application and job levels below boot.
struct WorkloadPath {
    static constexpr unsigned levels = 4;
    uint64_t ids[levels]{};
};

}
