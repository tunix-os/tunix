// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../services/supervisor.hpp"
#include <tunix/user_service.h>
#include <tunix/terminal_service.h>

namespace login {
/** Init-owned login lifecycle. Passwords stay in the worker/user-srv; init
 * retains the admitted public session record and an exact pending close per VT. */
class Manager {
public:
    Manager() : users_(TU_ROLE_USER), storage_(TU_ROLE_STORAGE) {}

    bool start(int nic, int compatibility);
    void collected(int pid, int status);
    void tick();
    void stop();

private:
    service::Supervisor users_, storage_;
    uint64_t storage_retry_ = 0, storage_started_ = 0;
    unsigned storage_attempts_ = 0;
    bool storage_running_ = false;

    struct Console {
        int child = -1, admission = -1;
        tunix_user_session admitted{};
        bool restore_pending = false, greeter_attempt = false, text_once = false;
        uint64_t closing = 0, reconcile_after = 0;
        uint64_t incarnation = 0, retry = 0;
    };

    Console* consoles_[TU_TERMINAL_VT_COUNT]{};

    int nic_ = -1, compatibility_ = -1;
    uint64_t retry_ = 0, started_ = 0;
    unsigned attempts_ = 0;
    bool managed_ = false, running_ = false, autologin_ = false, graphical_ = false,
         configured_ = false;
    void spawn(unsigned);
    void reconcile(Console&);
};
}
