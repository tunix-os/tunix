// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "state.hpp"
#include "pool.hpp"
#include "dependency_path.hpp"
#include <tunix.h>
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
#include <tunix/sync.h>
#endif

namespace service_reference {

constexpr unsigned connection_limit = 4;
constexpr unsigned worker_limit = 2;
constexpr unsigned dispatch_batch = 4;
class ServiceClient;

enum class Gate {
    accepted,
    claimed,
    committed,
    published,
    delivered,
    drained,
    before_poll,
    dependency_submitted,
    stopping,
    disconnected
};
#if TUNIX_SELF_TESTS
using TestGate = void (*)(void*, Gate, Identity, Key);
using TestNotifyGate = void (*)(void*, int);
#endif

struct Config {
    // Optional bounded operation adapter. Called after claim, outside runtime
    // locks, with private input and worker-owned output. It must finish its own
    // asynchronous work before returning; false publishes FAILED without replay.
    bool (*transform)(void*, const uint8_t*, uint32_t, uint8_t*){};
    void* transform_context{};
    /// Optional dispatcher-owned asynchronous transform forwarding. Exclusively
    /// borrow a connected, idle client until return; no other thread/callback may
    /// touch it. Incompatible with transform. Runtime abandons it on teardown.
    ServiceClient* transform_dependency{};
    DependencyPath dependency_path{};
    uint64_t instance{1};
    uid_t allowed_uid{};
    unsigned workers{worker_limit};
    unsigned slots{max_slots};
    unsigned setup_timeout_ms{2000};
#if TUNIX_PERF_TESTS
    bool profile_worker_queue{}; ///< Benchmark exact request/claim and last worker wake overlap.
    uint64_t
        timing_skip_requests{}; ///< Per-connection request IDs; trusted benchmark configuration.
#endif
    // Private worker -> dispatcher event; clients cannot access its state.
    // False selects the coalescing pipe backend explicitly (no auto fallback).
    bool shared_completion_event{true};
    Usage budget{connection_limit * max_slots, 8 * 1024 * 1024, 2 * connection_limit* max_slots};
#if TUNIX_SELF_TESTS
    bool fail_snapshot_allocation{};
    TestGate gate{};
    TestNotifyGate before_notify{};
    void* gate_context{};
#endif
};

#if TUNIX_PERF_TESTS
struct TransportStatistics {
    // Poll attempts include the dispatcher's combined event/FD wait calls;
    /// neither count proves that the thread actually parked.
    uint64_t sends{}, receives{}, polls{}, sent_bytes{}, received_bytes{};
};
#endif

struct Statistics {
    uint64_t accepted{}, completed{}, cancelled{}, expired{}, rejected{}, disconnected{};
    uint64_t peak_requests{}, send_blocked{}, notification_full{}, counter{};
    uint64_t completion_waits{}, completion_event_wakes{};
    uint64_t dependency_submitted{}, dependency_unknown{}, peak_dependencies{};
    Usage remaining{};
    unsigned workers_started{};
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
    tunix_sync_stats worker_waits{}, dispatcher_waits{};
#endif
#if TUNIX_PERF_TESTS
    tunix_thread_stats worker_execution{}, dispatcher_execution{};
    TransportStatistics transport{};
    tunix_wake_stats worker_wakes{}, dispatcher_wakes{};
    /// Whole-runtime samples, including warmup and teardown. Wall-clock intervals,
    /// not CPU time or scheduler wake-to-run latency.
    uint64_t worker_claims{}, worker_queue_ns{}, worker_wake_overlap_ns{}, workers_busy_at_accept{};
    uint64_t dependency_queue_samples{}, dependency_queue_ns{}, dependency_queue_max_ns{};
    uint64_t dependency_publish_ns{}, dependency_publish_max_ns{};
    uint64_t dependency_samples{}, dependency_wait_ns{}, dependency_wait_max_ns{};
    uint64_t dependency_retire_ns{}, dependency_retire_max_ns{};
#endif
};

/**
 * Runs on the calling dispatcher thread. Takes ownership of a nonblocking
 * seqpacket listener, including on failure. Borrows stop_fd: readable/HUP requests
 * shutdown. Only this dispatcher may close/reuse its endpoints. Joins workers and
 * retires every ledger before returning 0 or an errno value. Private-state
 * corruption/pthread invariant failure terminates the service process.
 */
int run_service(int listener, int stop_fd, const Config& config, Statistics& statistics);

/**
 * Source-compatible entry point; the dispatcher negotiates copied/shared mode.
 */
inline int run_copied_service(int listener, int stop_fd, const Config& config,
                              Statistics& statistics) {
    return run_service(listener, stop_fd, config, statistics);
}

struct Session {
    Identity identity{};
    uint32_t slots{};
    uint32_t payload_bytes{};
    Transport transport{Transport::copied};
};

/**
 * Bounded setup primitive used by ServiceClient (client.hpp). Returns a new
 * nonblocking CLOEXEC endpoint or -1/errno. Both peers authenticate creation
 * credentials; the client requires the launcher's exact service PID and explicit
 * expected UID (UINT32_MAX preserves the same-UID default).
 */
int connect_copied(int scope, const char* name, uint64_t instance, pid_t server, Session& session,
                   unsigned timeout_ms = 2000, uid_t expected_uid = UINT32_MAX);

/**
 * Shared setup uses the same authentication/deadline and maps the two offered
 * objects before READY. Requires an empty pool. Failure rolls back new mappings.
 */
int connect_shared(int scope, const char* name, uint64_t instance, pid_t server, Session& session,
                   SharedPool& pool, uint32_t payload_bytes = max_slot_bytes,
                   unsigned timeout_ms = 2000, uid_t expected_uid = UINT32_MAX);

/**
 * DONTWAIT receive with no ancillary room: kernel drops offered references;
 * any payload/control truncation fails with EINVAL. No received FDs can leak.
 */
ssize_t receive_copied(int fd, void* bytes, size_t capacity);
uint64_t monotonic_ns();

}
