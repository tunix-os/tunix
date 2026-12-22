// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::task_resource {
enum class Kind { thread, process, metadata, backing };
enum class Origin { kernel, user };
enum class Phase { reserved, live, retiring };
enum class Error { none, invalid, limit, memory, identity };

struct Limits {
    size_t threads, processes, bytes;
    size_t kernel_threads, kernel_processes, kernel_bytes;
};

/// Linux's boot policy budgets one eighth of RAM for thread backing.
constexpr Limits boot_limits(size_t managed_bytes, size_t thread_cost, size_t scheduler_max,
                             Limits overrides = {}) {
    constexpr size_t kernel_threads = 32, kernel_processes = 8, kernel_bytes = 4 * 1024 * 1024;
    const auto bytes = overrides.bytes ? overrides.bytes : managed_bytes / 8;
    const auto estimated = bytes / thread_cost;
    // Keep at least one user slot in the count budget even on tiny guests.
    const auto automatic = estimated <= kernel_threads ? kernel_threads + 1
                           : estimated > scheduler_max ? scheduler_max
                                                       : estimated;
    const auto threads = overrides.threads ? overrides.threads : automatic;
    const auto processes = overrides.processes ? overrides.processes : threads;
    return {threads,        processes,        bytes,
            kernel_threads, kernel_processes, bytes / 4 < kernel_bytes ? bytes / 4 : kernel_bytes};
}

struct Usage {
    size_t reserved = 0, live = 0, retiring = 0, bytes = 0;

    size_t count() const {
        return reserved + live + retiring;
    }
};

struct Statistics {
    Usage threads, processes, metadata, backing;
    size_t user_threads = 0, user_processes = 0, user_metadata = 0, user_backing = 0,
           user_bytes = 0;
    size_t bytes = 0, peak_bytes = 0;
    uint64_t denied = 0;
};

// Pure admission ledger. Caller serializes every operation. Charges include
// reservations and retirement backlog; no allocator or scheduler calls here.
class Budget {
public:
    constexpr explicit Budget(Limits limits) : limits_(limits) {}

    bool reserve(Kind kind, Origin origin, size_t bytes) {
        auto& usage = select(kind);
        const auto maximum = kind == Kind::thread    ? limits_.threads
                             : kind == Kind::process ? limits_.processes
                                                     : SIZE_MAX;
        const auto reserve = kind == Kind::thread    ? limits_.kernel_threads
                             : kind == Kind::process ? limits_.kernel_processes
                                                     : 0;
        auto& users = kind == Kind::thread     ? stats_.user_threads
                      : kind == Kind::process  ? stats_.user_processes
                      : kind == Kind::metadata ? stats_.user_metadata
                                               : stats_.user_backing;
        if (!bytes || reserve > maximum || limits_.kernel_bytes > limits_.bytes ||
            usage.count() >= maximum || bytes > limits_.bytes - stats_.bytes ||
            (origin == Origin::user &&
             (users >= maximum - reserve ||
              bytes > limits_.bytes - limits_.kernel_bytes - stats_.user_bytes))) {
            if (stats_.denied != UINT64_MAX)
                ++stats_.denied;
            return false;
        }
        ++usage.reserved;
        usage.bytes += bytes;
        stats_.bytes += bytes;
        if (stats_.bytes > stats_.peak_bytes)
            stats_.peak_bytes = stats_.bytes;
        if (origin == Origin::user) {
            ++users;
            stats_.user_bytes += bytes;
        }
        return true;
    }

    // Shadow-stack fault/exec change backing bytes without creating another task.
    bool resize_user_backing(size_t old_bytes, size_t new_bytes) {
        if (!old_bytes || !new_bytes || old_bytes > stats_.backing.bytes ||
            old_bytes > stats_.user_bytes)
            __builtin_trap();
        if (new_bytes > old_bytes) {
            const auto delta = new_bytes - old_bytes;
            if (delta > limits_.bytes - stats_.bytes ||
                delta > limits_.bytes - limits_.kernel_bytes - stats_.user_bytes) {
                if (stats_.denied != UINT64_MAX)
                    ++stats_.denied;
                return false;
            }
        }
        stats_.backing.bytes = stats_.backing.bytes - old_bytes + new_bytes;
        stats_.user_bytes = stats_.user_bytes - old_bytes + new_bytes;
        stats_.bytes = stats_.bytes - old_bytes + new_bytes;
        if (stats_.bytes > stats_.peak_bytes)
            stats_.peak_bytes = stats_.bytes;
        return true;
    }

    void transition(Kind kind, Phase from, Phase to) {
        auto& usage = select(kind);
        auto& old = counter(usage, from);
        if (!old)
            __builtin_trap();
        --old;
        ++counter(usage, to);
    }

    void release(Kind kind, Origin origin, Phase phase, size_t bytes) {
        auto& usage = select(kind);
        auto& count = counter(usage, phase);
        auto& users = kind == Kind::thread     ? stats_.user_threads
                      : kind == Kind::process  ? stats_.user_processes
                      : kind == Kind::metadata ? stats_.user_metadata
                                               : stats_.user_backing;
        if (!count || usage.bytes < bytes || stats_.bytes < bytes ||
            (origin == Origin::user && (!users || stats_.user_bytes < bytes)))
            __builtin_trap();
        --count;
        usage.bytes -= bytes;
        stats_.bytes -= bytes;
        if (origin == Origin::user) {
            --users;
            stats_.user_bytes -= bytes;
        }
    }

    const Statistics& statistics() const {
        return stats_;
    }

private:
    Usage& select(Kind kind) {
        return kind == Kind::thread     ? stats_.threads
               : kind == Kind::process  ? stats_.processes
               : kind == Kind::metadata ? stats_.metadata
                                        : stats_.backing;
    }

    static size_t& counter(Usage& usage, Phase phase) {
        return phase == Phase::reserved ? usage.reserved
               : phase == Phase::live   ? usage.live
                                        : usage.retiring;
    }

    Limits limits_;
    Statistics stats_;
};

// Internal generation identities never wrap or recycle. User PID recycling is
// a separate registry contract. Serialize this helper with its owning ledger.
class IdentitySequence {
public:
    constexpr explicit IdentitySequence(uint64_t first = 1) : next_(first) {}

    uint64_t take() {
        const auto result = next_;
        if (next_)
            ++next_;
        return result;
    }

private:
    uint64_t next_;
};
}
