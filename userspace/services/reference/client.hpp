// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "runtime.hpp"

namespace service_reference {

/** Connection identity and request key; tokens must not be replayed on reconnect. */
struct RequestToken {
    Identity identity{};
    Key key{};
};

enum class RequestState : uint8_t { submitted, accepted, terminal, rejected, unknown };

/** Observation snapshot; terminal state and acceptance are distinct protocol facts. */
struct RequestResult {
    RequestState state{};
    bool accepted{};
    Outcome outcome{};
    uint32_t size{};
    /// Copied private output or read-only shared output, valid until release/destruction.
    const uint8_t* data{};
};

/**
 * One event-loop owner, no concurrent calls (including close/destruction), no
 * signal-handler calls. Fixed storage, no per-request allocation. Never replay.
 * A client object connects once; reconnect uses a fresh object and fresh tokens.
 *
 * Event-loop client for the reference copied/shared protocol.
 * Connect with a delegated directory and expected peer identity, submit bounded
 * requests, dispatch replies, inspect tokens, then release each retained result.
 * UNKNOWN is not a retry instruction. Forked copies must not share this endpoint.
 * @see [Subsystem contract](native-services.md)
 */
class ServiceClient {
public:
    ServiceClient() = default;
    ~ServiceClient();
    ServiceClient(const ServiceClient&) = delete;
    ServiceClient& operator=(const ServiceClient&) = delete;

    /// Complete copied-mode setup with the expected server PID and instance.
    /// Returns 0 or -1/errno; expected_uid=UINT32_MAX requires the caller's effective UID.
    int connect(int scope, const char* name, uint64_t instance, pid_t server,
                unsigned timeout_ms = 2000, uid_t expected_uid = UINT32_MAX);

    /// As connect(), negotiating bounded shared payload storage during setup.
    int connect_shared(int scope, const char* name, uint64_t instance, pid_t server,
                       uint32_t payload_bytes = max_slot_bytes, unsigned timeout_ms = 2000,
                       uid_t expected_uid = UINT32_MAX);

    /// Borrow for poll only. No external receive/send/close or inherited users.
    int descriptor() const {
        return fd_;
    }

    /// Authenticated immediate peer, not proof of a complete distributed wait chain.
    ServiceNode peer() const {
        return {peer_pid_, session_.identity.instance};
    }

    /// Owner-only capacity, not a transport-readiness or successful-send promise.
    unsigned available() const;
    /// True only when this client retains no request tokens, including final results.
    bool idle() const;

    /// Nonblocking publication. Success creates a token, not proof of acceptance.
    /// An ambiguous send closes the connection and creates an UNKNOWN token.
    /// EAGAIN/validation failure leaves token and request/slot ownership unchanged.
    int submit(Operation operation, const void* input, uint32_t input_size,
               uint32_t output_capacity, RequestToken& token, uint64_t start_deadline = 0);
    /// Snapshot local state without receiving; returns -1/EINVAL for stale tokens.
    int inspect(RequestToken token, RequestResult& result) const;
    /// Drain a bounded batch, correlating all requests; consume queued replies
    /// before EOF. A protocol/transport failure preserves known final results.
    int dispatch();
    /// Absolute CLOCK_MONOTONIC deadline, zero for infinite. ETIMEDOUT/EINTR
    /// end only this call: token, slot, output and any acceptance remain owned.
    /// Returns 0 for terminal/rejected/unknown; inspect result.state explicitly.
    int wait(RequestToken token, RequestResult& result, uint64_t deadline = 0);
    /// Request cancellation once; success does not prove execution was rolled back.
    /// Keep dispatching and retain the token until a final result can be released.
    int cancel(RequestToken token);
    /// Final requests only. EAGAIN preserves ownership for retry. A terminal
    /// sends RELEASE before local slot reuse; rejected/unknown need no wire record.
    int release(RequestToken token);
    /// Explicit local abandonment; unresolved requests become unknown. Unlike
    /// dispatch/EOF this does not drain queued replies. Known finals are retained.
    void abandon();
#if TUNIX_PERF_TESTS
    // Owner-only snapshot; post-READY transport calls, including failed attempts.
    TransportStatistics transport_statistics() const {
        return transport_;
    }
#endif

private:
    struct Pending {
        bool used{}, accepted{}, cancel_sent{};
        uint64_t generation{1};
        Key key{};
        RequestState state{};
        Outcome outcome{};
        uint32_t capacity{}, size{};
        uint8_t output[max_inline]{};
    };

    const Pending* find(RequestToken token) const;
    int control(Kind kind, Key key);
    bool consume(const uint8_t* bytes, size_t count);
#if TUNIX_PERF_TESTS
    TransportStatistics transport_{};
#endif
    int fd_{-1};
    pid_t peer_pid_{};
    Session session_{};
    SharedPool pool_;
    uint64_t next_request_{1};
    Pending pending_[max_slots]{};
};

/**
 * Source compatibility for the original copied-only API.
 */
using CopiedClient = ServiceClient;

}
