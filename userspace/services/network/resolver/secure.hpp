// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2027 Tunix contributors

#pragma once
#include "socket_transport.hpp"
#include "cache.hpp"
#include <tunix/resolver.h>

namespace network::resolver {
/** Set the immutable private directory before starting resolver owners.
 * Missing HTTPS leaves classic DNS and plain DNSSEC operational. */
void start_protection(int directory, uint64_t instance);

/// Publish a ready signed replacement in the same directory, or zero on exit.
void publish_helper(uint64_t instance);

/** Per-owner, asynchronous authenticated DNS. Every DNSKEY/DS lookup reuses
 * the original route, endpoint, transport and absolute lookup budget. The
 * validator cannot issue sockets, and the TLS client cannot publish answers.
 * Only poll() makes progress. No engine callback reenters the resolver.
 */
class ProtectedTransport {
    struct Client;
    struct Context;
    struct Exchange;
    struct Queue;

    void* native_;
    void* engine_;
    uint64_t (*token_)(void*);
    unsigned (*random_)(void*);
    Submission (*send_)(void*, Attempt, Transport, const Server&, View, uint64_t);
    bool (*stop_)(void*, Attempt, uint64_t);
    Queue* queue_{};

    void retire(Context&);
    void cancel(Exchange&, uint64_t now);
    void receive(Exchange&, View, uint64_t now);
    void lost(uint64_t now);
    bool https_input(uint64_t now);
    Submission post(Exchange&);

public:
    template <class Backend>
    ProtectedTransport(SocketTransport<Backend>& native, Backend& engine)
        : native_(&native), engine_(&engine) {
        token_ = [](void* b) -> uint64_t { return static_cast<Backend*>(b)->token(); };
        random_ = [](void* b) -> unsigned { return static_cast<Backend*>(b)->random(); };
        send_ = [](void* t, Attempt a, Transport m, const Server& s, View v, uint64_t now) {
            return static_cast<SocketTransport<Backend>*>(t)->start(a, m, s, v, now);
        };
        stop_ = [](void* t, Attempt a, uint64_t now) {
            return static_cast<SocketTransport<Backend>*>(t)->stop(a, now);
        };
    }

    ~ProtectedTransport();
    ProtectedTransport(const ProtectedTransport&) = delete;
    ProtectedTransport& operator=(const ProtectedTransport&) = delete;

    /// Admission copies the borrowed question. A failed start owns nothing.
    Submission start(Attempt, Transport, const Server&, View, ResolverView, unsigned dnssec,
                     const CachePolicy&, const RetryPolicy&, uint64_t now);
    /// Cancel only the named attempt, retaining any shared key lookups.
    bool stop(Attempt, uint64_t now);
    /// Claim a native TCP/UDP event only if it belongs to a validator exchange.
    bool intercept(const SocketEvent&, uint64_t now);
    /// Returns a borrowed answer valid until the corresponding stop().
    bool poll(uint64_t now, unsigned budget, SocketEvent&);
    /// Add the private channel to the existing owner wait set when needed.
    bool interest(pollfd&) const;
    uint64_t next_deadline() const;
    void clear();
};
} // namespace network::resolver
