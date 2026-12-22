// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "auth.hpp"
#include "protocol.hpp"
#include <tunix/system_settings.h>

namespace service::users {
/** Per-connection administrative state. No login, account-edit or sudo cache
 * shares this approval. A worker owns it until the reply is published. */
struct Settings {
    tunix_settings_request request{};
    tunix_settings_reply reply{};
    uint32_t scope = 0; ///< Fixed by the first packet.
    uint64_t seat = 0;  ///< First observed activation. Rechecked on every authorization.
    RecentAuthentication recent{};
    tunix_time_settings original{};

    bool receive(const void* packet, uint64_t sequence);
    int authenticate(const Database&, Authenticator&, const Context&, uint64_t now, int64_t day);
    /** Under account publication, after rechecking the live seat. */
    int admit(const Database&, const Context&, uint64_t now, int64_t day);
};
} // namespace service::users
