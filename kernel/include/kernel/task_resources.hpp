#pragma once
#include <kernel/task_budget.hpp>

namespace kernel::task_resource {
// Transitional safety budgets, not storage dimensions. Stage 4 removes the
// H1 accounting bound before admitting larger populations.
constexpr size_t thread_limit = TUNIX_TASK_THREAD_LIMIT;
constexpr size_t process_limit = TUNIX_TASK_PROCESS_LIMIT;
constexpr size_t byte_limit = TUNIX_TASK_MEMORY_MIB * size_t(1024 * 1024);
static_assert(thread_limit >= 128 && thread_limit <= 4096);
static_assert(process_limit >= 64 && process_limit <= 4096);
static_assert(TUNIX_TASK_MEMORY_MIB >= 16 && TUNIX_TASK_MEMORY_MIB <= 1024);
#if TUNIX_SCHED_SHARED
static_assert(thread_limit <= 128, "H2 remains a bounded experiment");
#endif

// Move-only reservation, held until backing and object storage are reclaimed.
// Lifecycle mutations belong to the creator/off-stack owner, not arbitrary refs.
class Ticket {
public:
    Ticket() = default;
    ~Ticket();
    Ticket(const Ticket&) = delete;
    Ticket& operator=(const Ticket&) = delete;
    Ticket(Ticket&& other) noexcept;
    Ticket& operator=(Ticket&& other) noexcept;
    void commit();
    void retire();

    uint64_t identity() const {
        return identity_;
    }

    Origin origin() const {
        return origin_;
    }

private:
    friend Error reserve(Ticket&, Kind, Origin, size_t);
    uint64_t identity_ = 0;
    size_t bytes_ = 0;
    Kind kind_ = Kind::thread;
    Origin origin_ = Origin::kernel;
    Phase phase_ = Phase::reserved;
};

Error reserve(Ticket& ticket, Kind kind, Origin origin, size_t bytes);
Statistics statistics();
}
