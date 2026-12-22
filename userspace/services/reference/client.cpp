// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "client.hpp"
#include <sys/socket.h>
#include <poll.h>
#include <limits.h>

namespace service_reference {
namespace {

int fail(int error) {
    errno = error;
    return -1;
}

bool final(RequestState state) {
    return state == RequestState::terminal || state == RequestState::rejected ||
           state == RequestState::unknown;
}

}

ServiceClient::~ServiceClient() {
    abandon();
}

int ServiceClient::connect(int scope, const char* name, uint64_t instance, pid_t server,
                           unsigned timeout_ms, uid_t expected_uid) {
    if (session_.identity.instance) {
        return fail(EBUSY);
    }
    fd_ = connect_copied(scope, name, instance, server, session_, timeout_ms, expected_uid);
    if (fd_ >= 0)
        peer_pid_ = server;
    return fd_ < 0 ? -1 : 0;
}

int ServiceClient::connect_shared(int scope, const char* name, uint64_t instance, pid_t server,
                                  uint32_t payload_bytes, unsigned timeout_ms, uid_t expected_uid) {
    if (session_.identity.instance) {
        return fail(EBUSY);
    }
    fd_ = service_reference::connect_shared(scope, name, instance, server, session_, pool_,
                                            payload_bytes, timeout_ms, expected_uid);
    if (fd_ >= 0)
        peer_pid_ = server;
    return fd_ < 0 ? -1 : 0;
}

unsigned ServiceClient::available() const {
    unsigned count = 0;
    for (unsigned i = 0; i < session_.slots; ++i)
        count += !pending_[i].used && pending_[i].generation;
    return count;
}

bool ServiceClient::idle() const {
    for (const auto& pending : pending_)
        if (pending.used)
            return false;
    return true;
}

const ServiceClient::Pending* ServiceClient::find(RequestToken token) const {
    if (token.identity.instance != session_.identity.instance ||
        token.identity.connection != session_.identity.connection ||
        token.key.slot >= session_.slots) {
        return nullptr;
    }
    const auto& p = pending_[token.key.slot];
    return p.used && p.key.request == token.key.request && p.key.generation == token.key.generation
               ? &p
               : nullptr;
}

void ServiceClient::abandon() {
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
    for (auto& p : pending_) {
        if (p.used && !final(p.state)) {
            p.state = RequestState::unknown;
        }
    }
}

int ServiceClient::submit(Operation operation, const void* input, uint32_t input_size,
                          uint32_t output_capacity, RequestToken& token, uint64_t start_deadline) {
    if (fd_ < 0) {
        return fail(EPIPE);
    }
    if ((input_size && !input) || input_size > session_.payload_bytes ||
        output_capacity > session_.payload_bytes ||
        (operation != Operation::transform && operation != Operation::counter) ||
        (operation == Operation::transform && output_capacity < input_size) ||
        (operation == Operation::counter && (input_size || output_capacity < 8))) {
        return fail(EINVAL);
    }
    if (!next_request_) {
        return fail(EOVERFLOW);
    }
    unsigned slot = 0;
    while (slot < session_.slots && (pending_[slot].used || !pending_[slot].generation)) {
        ++slot;
    }
    if (slot == session_.slots) {
        return fail(EAGAIN);
    }
    auto& p = pending_[slot];
    Record record{};
    record.kind = Kind::submit;
    record.identity = session_.identity;
    record.key = {next_request_, p.generation, slot};
    record.code = uint32_t(operation);
    const bool shared = session_.transport == Transport::shared;
    record.input_size = input_size;
    record.inline_size = shared ? 0 : input_size;
    record.output_size = output_capacity;
    record.flags = (shared ? 0 : inline_flag) | (start_deadline ? deadline_flag : 0);
    record.start_deadline = start_deadline;
    uint8_t bytes[wire_size + max_inline];
    if (!encode_header(record, bytes, sizeof(bytes))) {
        return fail(EINVAL);
    }
    if (input_size) {
        memcpy(shared ? pool_.writable_input(slot) : bytes + wire_size, input, input_size);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    const size_t size = wire_size + record.inline_size;
    const ssize_t count = send(fd_, bytes, size, MSG_DONTWAIT | MSG_NOSIGNAL);
#if TUNIX_PERF_TESTS
    ++transport_.sends;
    if (count > 0) {
        transport_.sent_bytes += uint64_t(count);
    }
#endif
    if (count < 0 && errno == EAGAIN) {
        return -1;
    }
    // Everything other than a definitive DONTWAIT/EAGAIN is conservatively
    // published. Even without ACCEPTED, loss cannot prove the operation did not run.
    p.used = true;
    p.key = record.key;
    p.state = RequestState::submitted;
    p.capacity = output_capacity;
    token = {session_.identity, p.key};
    ++next_request_; // zero marks exhausted identity space; never wrap to a live ID.
    if (count != ssize_t(size)) {
        abandon();
    }
    return 0;
}

int ServiceClient::inspect(RequestToken token, RequestResult& result) const {
    const auto* p = find(token);
    if (!p) {
        return fail(EINVAL);
    }
    const uint8_t* output =
        session_.transport == Transport::shared ? pool_.output(token.key.slot) : p->output;
    result = {p->state, p->accepted, p->outcome, p->size, output};
    return 0;
}

bool ServiceClient::consume(const uint8_t* bytes, size_t count) {
    Record record{};
    if (!decode_record(bytes, count, session_.identity, record) ||
        !find({record.identity, record.key})) {
        return false;
    }
    auto& p = pending_[record.key.slot];
    if (record.kind == Kind::accepted && p.state == RequestState::submitted) {
        p.accepted = true;
        p.state = RequestState::accepted;
        return true;
    }
    if (record.kind == Kind::rejected && p.state == RequestState::submitted) {
        p.state = RequestState::rejected;
        return true;
    }
    if (record.kind != Kind::terminal || p.state != RequestState::accepted ||
        bool(record.flags & inline_flag) != (session_.transport == Transport::copied) ||
        record.output_size > p.capacity) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (session_.transport == Transport::copied) {
        memcpy(p.output, bytes + wire_size, record.output_size);
    }
    p.size = record.output_size;
    p.outcome = Outcome(record.code);
    p.state = RequestState::terminal;
    return true;
}

int ServiceClient::dispatch() {
    // Each live slot permits at most ACCEPTED + TERMINAL (or REJECTED). A
    // bounded pass yields to the owner even if the peer keeps the socket ready.
    for (unsigned i = 0; fd_ >= 0 && i < 2 * max_slots; ++i) {
        uint8_t bytes[wire_size + max_inline];
        const ssize_t count = receive_copied(fd_, bytes, sizeof(bytes));
#if TUNIX_PERF_TESTS
        ++transport_.receives;
        if (count > 0) {
            transport_.received_bytes += uint64_t(count);
        }
#endif
        if (count < 0 && errno == EAGAIN) {
            return 0;
        }
        if (count < 0 && errno == EINTR) {
            return -1;
        }
        if (!count) {
            abandon();
            return 0;
        }
        if (count < 0 || !consume(bytes, size_t(count))) {
            const int error = count < 0 ? errno : EINVAL;
            abandon();
            return fail(error);
        }
    }
    return 0;
}

int ServiceClient::wait(RequestToken token, RequestResult& result, uint64_t deadline) {
    for (;;) {
        const auto* p = find(token);
        if (!p) {
            return fail(EINVAL);
        }
        if (final(p->state)) {
            return inspect(token, result);
        }
        if (dispatch()) {
            return -1;
        }
        if (final(p->state)) {
            return inspect(token, result);
        }
        int timeout = -1;
        if (deadline) {
            const uint64_t now = monotonic_ns();
            if (now >= deadline) {
                return fail(ETIMEDOUT);
            }
            const uint64_t left = deadline - now;
            const uint64_t milliseconds = left / 1000000 + (left % 1000000 != 0);
            timeout = milliseconds > INT_MAX ? INT_MAX : int(milliseconds);
        }
        pollfd event{fd_, POLLIN, 0};
#if TUNIX_PERF_TESTS
        ++transport_.polls;
#endif
        if (poll(&event, 1, timeout) < 0) {
            // EINTR is local to this wait, with all request ownership intact.
            return -1;
        }
    }
}

int ServiceClient::control(Kind kind, Key key) {
    Record record{};
    record.kind = kind;
    record.identity = session_.identity;
    record.key = key;
    uint8_t bytes[wire_size];
    if (!encode_header(record, bytes, sizeof(bytes))) {
        return fail(EINVAL);
    }
    const ssize_t count = send(fd_, bytes, sizeof(bytes), MSG_DONTWAIT | MSG_NOSIGNAL);
#if TUNIX_PERF_TESTS
    ++transport_.sends;
    if (count > 0) {
        transport_.sent_bytes += uint64_t(count);
    }
#endif
    if (count == sizeof(bytes)) {
        return 0;
    }
    if (count < 0 && errno == EAGAIN) {
        return -1;
    }
    const int error = count < 0 ? errno : EIO;
    abandon();
    return fail(error);
}

int ServiceClient::cancel(RequestToken token) {
    const auto* p = find(token);
    if (!p) {
        return fail(EINVAL);
    }
    if (final(p->state) || p->cancel_sent) {
        return 0;
    }
    if (control(Kind::cancel, p->key)) {
        return -1;
    }
    pending_[token.key.slot].cancel_sent = true;
    return 0;
}

int ServiceClient::release(RequestToken token) {
    const auto* p = find(token);
    if (!p) {
        return fail(EINVAL);
    }
    if (!final(p->state)) {
        return fail(EBUSY);
    }
    if (p->state == RequestState::terminal && fd_ >= 0 && control(Kind::release, p->key)) {
        return -1;
    }
    uint64_t generation = p->generation;
    // Rejection consumes an ID but never acquired a server lease/generation.
    if (p->state == RequestState::terminal) {
        ++generation; // zero makes this slot unavailable; reconnect before wrap.
    }
    pending_[token.key.slot] = Pending{};
    pending_[token.key.slot].generation = generation;
    return 0;
}

}
