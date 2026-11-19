#pragma once
#include <kernel/task_budget.hpp>

namespace kernel::task_resource {
// Safety budgets, not storage dimensions. H1 arithmetic supports up to 2^20
// members; H2 retains its explicitly bounded experimental contract.
constexpr size_t thread_limit = TUNIX_TASK_THREAD_LIMIT;
constexpr size_t process_limit = TUNIX_TASK_PROCESS_LIMIT;
constexpr size_t byte_limit = TUNIX_TASK_MEMORY_MIB * size_t(1024 * 1024);
static_assert(thread_limit >= 128 && thread_limit <= (1ull << 20));
static_assert(process_limit >= 64 && process_limit <= (1ull << 20));
static_assert(TUNIX_TASK_MEMORY_MIB >= 16 && TUNIX_TASK_MEMORY_MIB <= 65536);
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
    bool resize_user_backing(size_t bytes);
    size_t bytes() const { return bytes_; }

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
