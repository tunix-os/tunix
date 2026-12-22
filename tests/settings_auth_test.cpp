// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/user/settings.hpp"
#include <tunix/internal/time_config.hpp>
#include <assert.h>
#include <stdio.h>
#include <string>

namespace {
using namespace service::users;

void test_time_config() {
    using namespace tunix::time_config;
    for (auto name : {"UTC", "America/Indiana/Knox", "Etc/GMT+6", "Asia/Kathmandu"})
        assert(zone_name(name));
    for (auto name : {"", ":", ":UTC", "/tmp", "../etc", "zone//district", "zone/", "a\nb"})
        assert(!zone_name(name));
    for (auto name : {"pool.ntp.org", "local.", "0.test-site.example", "192.0.2.1", "2001:db8::1"})
        assert(server_name(name));
    for (auto name : {"", ".", ".bad", "test..example", "host:123", "host.\n", "host name", "-a",
                      "a-", "bad.0-.test", "999.0.2.1", "https://clock", "::xyz", "1.2.3"})
        assert(!server_name(name));
    const std::string label(63, 'a');
    assert(server_name((label + ".org").c_str()));
    assert(!server_name((label + "x.org").c_str()));
    const auto longest = label + "." + label + "." + label + "." + label.substr(0, 61);
    assert(server_name((longest + ".").c_str()) && !server_name((longest + "a").c_str()));
    tunix_time_settings value{};
    char pairs[] = "server=2001:db8::1\nformat=12";
    assert(!parse_preferences(value, pairs) && value.hours == 12 &&
           !strcmp(value.server, "2001:db8::1"));
    for (std::string invalid : {"format=12\nformat=24\n", "server=a\nserver=b", "server=\n",
                                "format=23", "server=/absolute/path", "command=run"})
        assert(parse_preferences(value, invalid.data()) == EINVAL);
}

tunix_settings_request packet(uint32_t operation) {
    tunix_settings_request request{};
    request.version = TUNIX_SETTINGS_V1;
    request.operation = operation;
    request.sequence = operation == TU_SETTINGS_APPLY ? 2 : 1;
    request.scope = TU_SETTINGS_TIME;
    request.size = sizeof(request);
    return request;
}
} // namespace

void test_settings(Database& db, Authenticator& auth, int alice, int bob) {
    test_time_config();
    constexpr int day = 21000;
    Context admin{db.accounts[alice].uid, 21, 1, 45, 12, false};
    auto user = admin;
    user.uid = db.accounts[bob].uid;
    Settings panel{};
    panel.seat = admin.generation;
    auto read = packet(TU_SETTINGS_READ);
    auto unlock = packet(TU_SETTINGS_UNLOCK);
    auto apply = packet(TU_SETTINGS_APPLY);
    assert(!panel.receive(&apply, 1));
    assert(!panel.receive(&read, 2));
    assert(panel.receive(&read, 1));
    assert(!panel.authenticate(db, auth, user, 1, day) && !panel.reply.status);
    assert(panel.receive(&apply, 2) && panel.admit(db, user, 2, day) == ESTALE);
    assert(panel.receive(&unlock, 1));
    assert(panel.authenticate(db, auth, user, 1, day) == EPERM);
    assert(panel.authenticate(db, auth, admin, 1, day) == EACCES);
    unlock.scope = UINT32_MAX;
    assert(!panel.receive(&unlock, 1));
    unlock.scope = TU_SETTINGS_TIME;
    unlock.password[10] = 'x';
    assert(!panel.receive(&unlock, 1));
    unlock.password[10] = 0;
    strcpy(unlock.password, "test-alice");
    assert(panel.receive(&unlock, 1));
    assert(!panel.authenticate(db, auth, admin, 1, day));
    assert(!panel.request.password[0] && !panel.admit(db, admin, 2, day));
    const auto expires = panel.reply.until;
    assert(expires && (panel.reply.status & TU_SETTINGS_ADMIN));
    assert(panel.receive(&apply, 2));
    auto expect_stale = [&](Context caller, uint64_t now = 3) {
        auto attempt = panel;
        assert(attempt.admit(db, caller, now, day) == ESTALE);
    };
    expect_stale(admin, expires);
    expect_stale(user);
    auto other = admin;
    ++other.generation;
    expect_stale(other);
    other = admin;
    ++other.connection;
    expect_stale(other);
    other = admin;
    ++other.login;
    expect_stale(other);
    ++db.revision;
    expect_stale(admin);
    --db.revision;
    assert(!panel.admit(db, admin, 3, day));
    assert(panel.admit(db, admin, 4, day) == ESTALE && !panel.receive(&apply, 3));

    // uid 0 still has to explicitly unlock on the active seat.
    admin.uid = 0;
    Settings root{};
    root.seat = admin.generation;
    assert(!root.receive(&apply, 2));
    unlock = packet(TU_SETTINGS_UNLOCK);
    assert(root.receive(&unlock, 1) && !root.authenticate(db, auth, admin, 1, day));
    assert(!root.admit(db, admin, 2, day));
    assert(root.receive(&apply, 2) && !root.admit(db, admin, 3, day));
    assert(root.admit(db, admin, 4, day) == ESTALE);
    Settings users{};
    users.seat = admin.generation;
    unlock.scope = TU_SETTINGS_USERS;
    assert(users.receive(&unlock, 1) && !users.authenticate(db, auth, admin, 1, day));
    assert(!users.admit(db, admin, 2, day));
    assert(!users.receive(&apply, 2)); // Never redeem on a different page.
    apply.scope = TU_SETTINGS_USERS;
    apply.user.action = TU_ACCOUNT_CREATE;
    apply.user.administrator = 1;
    strcpy(apply.user.name, "timothy");
    strcpy(apply.user.secret, "test-secret");
    assert(users.receive(&apply, 2));
    assert(!users.admit(db, admin, 3, day) && users.admit(db, admin, 4, day) == ESTALE);
    apply.user.administrator = 2;
    assert(!users.receive(&apply, 2));
    puts(
        "PASS: desktop settings packet, admin policy, single use, expiry, seat and time preferences");
}
