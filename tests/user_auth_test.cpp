// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/user/auth.hpp"
#include <assert.h>
#include <errno.h>
#include <memory>
#include <stdio.h>
#include <string.h>

void test_settings(service::users::Database&, service::users::Authenticator&, int alice, int bob);

int main() {
    using namespace service::users;
    auto db = std::make_unique<Database>();
    assert(!db->account_slot() && !db->group_slot());
    db->accounts[0].used = true;
    strcpy(db->accounts[0].name, "root");
    strcpy(db->accounts[0].home, "/root");
    strcpy(db->accounts[0].shell, "/bin/sh");
    strcpy(db->accounts[0].hash, "!");
    db->groups[0].used = true;
    strcpy(db->groups[0].name, "root");
    const int staff = db->add_group("staff");
    const int alice = db->add_user("alice", db->groups[staff].gid, "/home/alice", "/usr/bin/zsh");
    const int bob = db->add_user("bob", db->groups[staff].gid, "/home/bob", "/bin/sh");
    assert(alice >= 0 && bob >= 0 && db->add_group("admin") >= 0);
    Password hasher;
    assert(!hasher.generate("test-alice", db->accounts[alice].hash, 1));
    assert(!hasher.generate("test-bob", db->accounts[bob].hash, 1));
    assert(!db->membership("alice", "admin", true) && !db->validate());
    Authenticator auth;
    assert(!auth.initialize(1));
    test_settings(*db, auth, alice, bob);
    Context login{0, 11, 1, 1, 0, true};
    auto decision = auth.authenticate(*db, login, Purpose::login, "alice", "test-alice", 1, 21000);
    assert(!decision.error && decision.uid == db->accounts[alice].uid &&
           decision.groups.size() == 2);
    assert(auth.authenticate(*db, login, Purpose::login, "alice", "wrong", 1, 21000).error ==
           EACCES);
    assert(auth.authenticate(*db, login, Purpose::login, "nobody", "tunix dummy verification input",
                             1, 21000)
               .error == EACCES);
    assert(auth.authenticate(*db, login, Purpose::login, "root", "", 1, 21000).error == EACCES);
    assert(Authenticator::ssh_account(*db, "root", 21000).error == EACCES);
    assert(Authenticator::ssh_account(*db, "unknown", 21000).error == EACCES);
    auto ssh = Authenticator::ssh_account(*db, "alice", 21000);
    assert(!ssh.error && ssh.uid == decision.uid && ssh.groups.size() == decision.groups.size());
    Context remote{1001, 19, 0, 0, 0, false};
    assert(!auth.authenticate(*db, remote, Purpose::remote_login, "alice", "test-alice", 1, 21000)
                .error);
    assert(auth.authenticate(*db, remote, Purpose::remote_login, "root", "", 1, 21000).error ==
           EACCES);
    assert(auth.authenticate(*db, remote, Purpose::login, "alice", "test-alice", 1, 21000).error ==
           EPERM);
    Context caller{db->accounts[alice].uid, 12, 1, 1, 44, false};
    // A valid hash for the demo greeter is not permission for a different
    // user to switch to the demo account with an empty password.
    assert(!hasher.generate("", db->accounts[0].hash, 1));
    assert(!auth.authenticate(*db, login, Purpose::login, "root", "", 1, 21000).error);
    assert(auth.authenticate(*db, caller, Purpose::switch_user, "root", "", 1, 21000).error ==
           EACCES);
    strcpy(db->accounts[0].hash, "!");
    assert(auth.authenticate(*db, caller, Purpose::login, "alice", "test-alice", 1, 21000).error ==
           EPERM);
    assert(
        auth.authenticate(*db, caller, Purpose::switch_user, "bob", "test-alice", 1, 21000).error ==
        EACCES);
    assert(
        !auth.authenticate(*db, caller, Purpose::switch_user, "bob", "test-bob", 1, 21000).error);
    RecentAuthentication recent;
    decision =
        auth.authenticate(*db, caller, Purpose::elevate, "root", "test-alice", 1, 21000, &recent);
    assert(!decision.error && decision.uid == 0 && recent.subject == caller.uid);
    assert(!auth.authenticate(*db, caller, Purpose::elevate, "root", "", 2, 21000, &recent).error);
    assert(Authenticator::administration_allowed(*db, caller, recent, 2, 21000));
    assert(!Authenticator::administration_allowed(*db, caller, recent, recent.until, 21000));
    auto foreign = caller;
    ++foreign.login;
    assert(!Authenticator::administration_allowed(*db, foreign, recent, 2, 21000));
    ++db->revision;
    assert(!Authenticator::administration_allowed(*db, caller, recent, 2, 21000));
    --db->revision;
    ++db->revision;
    assert(auth.authenticate(*db, caller, Purpose::elevate, "root", "", 3, 21000, &recent).error ==
           EACCES);
    assert(
        !auth.authenticate(*db, caller, Purpose::elevate, "root", "test-alice", 4, 21000, &recent)
             .error);
    ++caller.generation;
    assert(auth.authenticate(*db, caller, Purpose::elevate, "root", "", 5, 21000, &recent).error ==
           EACCES);
    assert(!db->membership("alice", "admin", false));
    ++db->revision;
    assert(auth.authenticate(*db, caller, Purpose::elevate, "root", "test-alice", 6, 21000).error ==
           EPERM);
    auto& account = db->accounts[alice];
    account.aging[0] = 20000;
    account.aging[2] = 10;
    decision = auth.authenticate(*db, login, Purpose::login, "alice", "test-alice", 1, 21000);
    assert(decision.error == EACCES && decision.password_change_required);
    assert(
        !auth.authenticate(*db, caller, Purpose::change_password, "alice", "test-alice", 1, 21000)
             .error);
    assert(Authenticator::ssh_account(*db, "alice", 21000).error == EACCES);
    account.aging[4] = 5;
    assert(auth.authenticate(*db, caller, Purpose::change_password, "alice", "test-alice", 1, 21000)
               .error == EACCES);
    account.aging[0] = 21000;
    account.aging[1] = 7;
    assert(auth.authenticate(*db, caller, Purpose::change_password, "alice", "test-alice", 1, 21001)
               .error == EPERM);
    account.aging[5] = 21000;
    assert(auth.authenticate(*db, login, Purpose::login, "alice", "test-alice", 1, 21000).error ==
           EACCES);
    puts("PASS: login/su/sudo policy, independent authorization, scoped cache and shadow aging");
}
