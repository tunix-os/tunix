// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace service::users {
/** Immutable startup policy from root-owned /etc/user-srv.conf. Bounds limit
 * work and memory even for a corrupt file; missing files retain these defaults.
 * No CPU affinity or extra timer threads accompany additional hash workers. */
struct Config {
    unsigned workers = 2, password_cost = 5, attempts = 16;
    uint64_t denied_delay = 1000000000, conversation_timeout = 60000000000;
    uint64_t rate_window = 10000000000;
    uint64_t sudo_timeout = 300000000000; ///< Monotonic nanoseconds. Zero disables reuse.
    int parse(const char*, size_t);
    int load(const char* path = "/etc/user-srv.conf", uint32_t owner = 0);
};
}
