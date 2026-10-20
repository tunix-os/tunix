#pragma once

#include "state.hpp"
#include <tunix.h>
#if TUNIX_SELF_TESTS
#include <tunix/sync.h>
#endif

namespace service_reference {

constexpr unsigned connection_limit = 4;
constexpr unsigned worker_limit = 2;
constexpr unsigned dispatch_batch = 4;

enum class Gate {
    accepted,
    claimed,
    committed,
    published,
    delivered,
    drained,
    before_poll,
    stopping
};
#if TUNIX_SELF_TESTS
using TestGate = void (*)(void*, Gate, Identity, Key);
#endif

struct Config {
    uint64_t instance{1};
    uid_t allowed_uid{};
    unsigned workers{worker_limit};
    unsigned slots{max_slots};
    unsigned setup_timeout_ms{2000};
    Usage budget{connection_limit * max_slots, 128 * 1024, 2 * connection_limit* max_slots};
#if TUNIX_SELF_TESTS
    TestGate gate{};
    void* gate_context{};
#endif
};

struct Statistics {
    uint64_t accepted{}, completed{}, cancelled{}, expired{}, rejected{}, disconnected{};
    uint64_t peak_requests{}, send_blocked{}, notification_full{}, counter{};
    Usage remaining{};
    unsigned workers_started{};
#if TUNIX_SELF_TESTS
    tunix_sync_stats worker_waits{}, dispatcher_waits{};
#endif
};

// Runs on the calling dispatcher thread. Takes ownership of a nonblocking
// seqpacket listener, including on failure. Borrows stop_fd: readable/HUP requests
// shutdown. Only this dispatcher may close/reuse its endpoints. Joins workers and
// retires every ledger before returning 0 or an errno value. Private-state
// corruption/pthread invariant failure terminates the service process.
int run_copied_service(int listener, int stop_fd, const Config& config, Statistics& statistics);

struct Session {
    Identity identity{};
    uint32_t slots{};
    uint32_t payload_bytes{};
};

// Bounded setup helper, not a request/wait/replay client library. Returns a new
// nonblocking CLOEXEC endpoint or -1/errno. Both peers authenticate creation
// credentials; this client requires the launcher's exact service PID and own UID.
int connect_copied(int scope, const char* name, uint64_t instance, pid_t server, Session& session,
                   unsigned timeout_ms = 2000);

// DONTWAIT receive with no ancillary room: kernel drops offered references;
// any payload/control truncation fails with EINVAL. No received FDs can leak.
ssize_t receive_copied(int fd, void* bytes, size_t capacity);
uint64_t monotonic_ns();

}
