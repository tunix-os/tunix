// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/user_service.h>
#include <tunix/internal/object_index.hpp>

namespace service::users {
/** Ephemeral login roster, serialized by the account-control mutex. Identity is
 * the kernel login incarnation, independent of POSIX SID and current effective
 * UID. Init restores live records after provider replacement and retires exact
 * identities after their leaders exit; no PID-only retargeting or per-UID kill.
 */
class Sessions {
public:
    Sessions() = default;
    Sessions(const Sessions&) = delete;
    Sessions& operator=(const Sessions&) = delete;
    ~Sessions();
    int open(const tunix_user_session&, bool restore = false);
    int close(uint64_t identity);
    bool next(uint64_t after, tunix_user_session&) const;

private:
    struct Entry {
        tunix::internal::ObjectNode node;
        tunix_user_session record;
    };

    tunix::internal::ObjectIndex entries_;
};
}
