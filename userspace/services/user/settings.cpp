// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "settings.hpp"
#include <errno.h>
#include <string.h>

namespace service::users {

bool Settings::receive(const void* packet, uint64_t sequence) {
    memcpy(&request, packet, sizeof(request));
    reply = {};
    reply.version = TUNIX_SETTINGS_V1;
    reply.size = sizeof(reply);
    reply.sequence = sequence;
    if (request.version != TUNIX_SETTINGS_V1 || request.size != sizeof(request) ||
        (request.scope != TU_SETTINGS_TIME && request.scope != TU_SETTINGS_USERS) || !sequence ||
        request.sequence != sequence || request.reserved ||
        !canonical(request.password, sizeof(request.password)))
        return false;
    if (sequence == 1)
        scope = request.scope;
    if (scope != request.scope)
        return false;
    if (scope == TU_SETTINGS_USERS && request.operation == TU_SETTINGS_APPLY) {
        const auto& u = request.user;
        // The smaller account payload must leave the rest of the union zero.
        constexpr size_t end = offsetof(tunix_settings_request, user) +
                               offsetof(tunix_settings_user, secret) + sizeof(u.secret);
        const auto* bytes = reinterpret_cast<const char*>(&request);
        for (size_t i = end; i < offsetof(tunix_settings_request, utc_seconds); ++i)
            if (bytes[i])
                return false;
        return sequence == 2 && !request.password[0] && !request.utc_seconds &&
               !request.set_clock && u.administrator <= 1 && canonical(u.name, sizeof(u.name)) &&
               canonical(u.description, sizeof(u.description)) &&
               canonical(u.secret, sizeof(u.secret));
    }
    if (!canonical(request.time.zone, sizeof(request.time.zone)) ||
        !canonical(request.time.server, sizeof(request.time.server)))
        return false;
    // Unlock always starts a new conversation. The sole follow-up is an
    // apply, even when it fails. A read-only inquiry cannot become a grant.
    if (request.operation == TU_SETTINGS_APPLY)
        return sequence == 2 && !request.password[0];
    constexpr tunix_time_settings empty{};
    return sequence == 1 &&
           (request.operation == TU_SETTINGS_UNLOCK ||
            (request.operation == TU_SETTINGS_READ && !request.password[0])) &&
           !request.set_clock && !request.utc_seconds &&
           !memcmp(&request.time, &empty, sizeof(empty));
}

int Settings::authenticate(const Database& db, Authenticator& auth, const Context& context,
                           uint64_t now, int64_t day) {
    const int slot = db.user(context.uid);
    if (slot < 0 || !db.administrator(unsigned(slot)))
        return request.operation == TU_SETTINGS_READ ? 0 : EPERM;
    reply.status |= TU_SETTINGS_ADMIN;
    if (request.operation != TU_SETTINGS_UNLOCK)
        return 0;
    recent = {};
    const auto decision = auth.authenticate(db, context, Purpose::elevate, db.accounts[slot].name,
                                            request.password, now, day, &recent);
    explicit_bzero(request.password, sizeof(request.password));
    return decision.error;
}

int Settings::admit(const Database& db, const Context& context, uint64_t now, int64_t day) {
    if (request.operation == TU_SETTINGS_READ)
        return 0;
    if (!now || !seat || context.generation != seat || recent.context.generation != seat ||
        recent.context.login != context.login || recent.subject != context.uid ||
        recent.context.connection != context.connection || !recent.until || now >= recent.until ||
        recent.revision != db.revision ||
        !Authenticator::administration_allowed(db, context, recent, now, day))
        return ESTALE;
    if (request.operation == TU_SETTINGS_UNLOCK)
        reply.until = recent.until;
    else
        recent = {};
    return 0;
}
} // namespace service::users
