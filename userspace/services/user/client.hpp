// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/user_service.h>

namespace service::users {
/** One private nonreplayable control conversation. No concurrent users; forked
 * children close/reconnect, and exec closes the connection. The inherited scope
 * conveys discovery only; the server separately checks connection authority. */
class Client {
public:
    Client() = default;
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    int connect(int scope, unsigned timeout_ms = 5000);
    /** Open a fresh, connect-only scope for this foreground login. Works
     * on SSH PTYs too, without accepting a broker named by the environment. */
    int connect_login();
    /** A transport failure has an unknown outcome once send succeeds. Never
     * automatically reconnect/replay password edits, account creation or launch. */
    int call(tunix_user_request&, tunix_user_reply&, unsigned timeout_ms = 30000,
             int requester_proof = -1, int* groups_descriptor = nullptr);
    void close();

private:
    int fd_ = -1;
    uint64_t next_ = 1;
};
}
