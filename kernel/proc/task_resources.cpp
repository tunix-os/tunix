// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/task_resources.hpp>
#include <kernel/debug.hpp>
#include <kernel/fair_account.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::task_resource {
namespace {
SpinLock lock;
constexpr size_t thread_override = TUNIX_TASK_THREAD_LIMIT;
constexpr size_t process_override = TUNIX_TASK_PROCESS_LIMIT;
constexpr size_t byte_override = TUNIX_TASK_MEMORY_MIB * size_t(1024 * 1024);
static_assert(!thread_override ||
              (thread_override >= 128 && thread_override <= sched::FairAccount::maximum_members));
static_assert(!process_override || (process_override >= 64 && process_override <= INT32_MAX));
static_assert(TUNIX_TASK_MEMORY_MIB >= 0 &&
              size_t(TUNIX_TASK_MEMORY_MIB) <= SIZE_MAX / (1024 * 1024));
constinit Limits admitted{};
constinit Budget budget(Limits{});
constinit IdentitySequence thread_ids(1), process_ids(2), metadata_ids(1);
}

void initialize(size_t managed_bytes, size_t thread_cost) {
    if (admitted.bytes || !managed_bytes || !thread_cost || budget.statistics().bytes)
        debug::panic("task-resource", "invalid boot budget publication");
    admitted = boot_limits(managed_bytes, thread_cost, sched::FairAccount::maximum_members,
                           {thread_override, process_override, byte_override, 0, 0, 0});
    budget = Budget(admitted);
    KLOG(info, "task-resource", "admission threads=%u processes=%u bytes=%u",
         uint64_t(admitted.threads), uint64_t(admitted.processes), uint64_t(admitted.bytes));
}

const Limits& limits() {
    return admitted;
}

Error reserve(Ticket& t, Kind kind, Origin origin, size_t bytes) {
    if (t.identity_)
        return Error::invalid;
    LockedIrq guard(lock);
    if (!budget.reserve(kind, origin, bytes))
        return Error::limit;
    const auto id = (kind == Kind::thread    ? thread_ids
                     : kind == Kind::process ? process_ids
                                             : metadata_ids)
                        .take();
    if (!id) {
        budget.release(kind, origin, Phase::reserved, bytes);
        return Error::identity;
    }
    t.identity_ = id;
    t.bytes_ = bytes;
    t.kind_ = kind;
    t.origin_ = origin;
    t.phase_ = Phase::reserved;
    return Error::none;
}

Ticket::Ticket(Ticket&& other) noexcept {
    *this = static_cast<Ticket&&>(other);
}

Ticket& Ticket::operator=(Ticket&& other) noexcept {
    if (identity_ || this == &other)
        __builtin_trap();
    identity_ = other.identity_;
    bytes_ = other.bytes_;
    kind_ = other.kind_;
    origin_ = other.origin_;
    phase_ = other.phase_;
    other.identity_ = 0;
    return *this;
}

Ticket::~Ticket() {
    if (identity_) {
        LockedIrq guard(lock);
        budget.release(kind_, origin_, phase_, bytes_);
    }
}

void Ticket::commit() {
    if (!identity_ || phase_ != Phase::reserved)
        __builtin_trap();
    LockedIrq guard(lock);
    budget.transition(kind_, phase_, Phase::live);
    phase_ = Phase::live;
}

bool Ticket::resize_user_backing(size_t bytes) {
    LockedIrq guard(lock);
    if (!identity_ || kind_ != Kind::backing || origin_ != Origin::user || phase_ != Phase::live)
        __builtin_trap();
    if (!budget.resize_user_backing(bytes_, bytes))
        return false;
    bytes_ = bytes;
    return true;
}

void Ticket::retire() {
    if (!identity_ || phase_ != Phase::live)
        __builtin_trap();
    LockedIrq guard(lock);
    budget.transition(kind_, phase_, Phase::retiring);
    phase_ = Phase::retiring;
}

Statistics statistics() {
    LockedIrq guard(lock);
    return budget.statistics();
}
}
