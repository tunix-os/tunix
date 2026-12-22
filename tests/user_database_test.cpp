// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/user/database.hpp"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <memory>

int main() {
    using namespace service::users;
    auto value = std::make_unique<Database>();
    auto& db = *value;
    assert(db.validate() == EINVAL);
    assert(!db.account_slot() && !db.group_slot());
    db.accounts[0].used = true;
    strcpy(db.accounts[0].name, "root");
    strcpy(db.accounts[0].home, "/root");
    strcpy(db.accounts[0].shell, "/bin/sh");
    strcpy(db.accounts[0].hash, "!");
    db.groups[0].used = true;
    strcpy(db.groups[0].name, "root");
    assert(!db.validate());
    {
        Database services;
        assert(services.clone_from(db));
        constexpr auto system = IdClass::system;
        auto service = [&](const char* name, uint32_t gid) {
            return services.add_user(name, gid, "/nonexistent", "/usr/sbin/nologin", system);
        };
        // Fixed identities are unavailable to ordinary users even on a
        // minimal image. Only bootstrap may add a core identity.
        assert(services.add_group("network", system) == -EPERM);
        assert(service("device", 0) == -EPERM);
        assert(services.add_group("sshd") == -EPERM);
        assert(services.add_user("sshd", 0, "/", "/bin/sh") == -EPERM);
        // Imported ownership may already occupy a reserved GID under a
        // different name. Explicit -g must not bypass that collision.
        const int foreign = services.add_group("foreign");
        assert(foreign >= 0);
        services.groups[foreign].gid = 101;
        assert(services.add_group("sshd-auth", system) == -EEXIST);
        assert(service("sshd-auth", 101) == -EINVAL);
        assert(services.clone_from(db));
        for (unsigned id = 999; id >= 100; --id) {
            bool reserved = false;
            for (const auto& row : tunix::accounts::fixed_identities)
                reserved |= id == row.id;
            if (reserved)
                continue;
            char name[32];
            snprintf(name, sizeof(name), "daemon%u", id);
            const int group = services.add_group(name, system);
            assert(group > 0 && services.groups[group].gid == id);
            const int user = service(name, id);
            assert(user > 0 && services.accounts[user].uid == id);
            assert(!strcmp(services.accounts[user].hash, "!"));
        }
        assert(services.add_group("overflow", system) == -ENOSPC);
        assert(service("overflow", 0) == -ENOSPC);
        assert(services.group("overflow") < 0 && services.user("overflow") < 0);
        assert(services.next_uid == 1000 && services.next_gid == 1000);
        const int ssh = services.add_group("sshd", system);
        assert(ssh > 0 && services.groups[ssh].gid == 100);
        assert(service("sshd", 999) == -EINVAL);
        const int ssh_user = service("sshd", 100);
        assert(ssh_user > 0 && services.accounts[ssh_user].uid == 100);
        assert(services.remove_user("sshd") == EPERM && services.remove_group("sshd") == EPERM);
        const int team = services.add_group("timothy");
        assert(team > 0 && services.groups[team].gid == 1000);
        const int login = services.add_user("timothy", 1000, "/home/timothy", "/bin/sh");
        assert(login > 0 && services.accounts[login].uid == 1000);
        assert(services.rename_group("timothy", "sshd-auth") == EPERM);
        assert(services.rename_user("timothy", "sshd-auth") == EPERM);
        assert(!services.validate());
        puts("PASS: fixed package reservations, system UID/GID exhaustion and login independence");
    }
    const int staff = db.add_group("staff");
    const int alice = db.add_user("alice", db.groups[staff].gid, "/home/alice", "/usr/bin/zsh");
    assert(staff >= 0 && alice >= 0 && db.accounts[alice].uid == 1000);
    assert(!db.validate());
    assert(db.add_user("alice", 0, "/", "/bin/sh") == -EEXIST);
    assert(db.add_user("../bad", 0, "/", "/bin/sh") == -EINVAL);
    assert(db.add_user("bad", 0, "relative", "/bin/sh") == -EINVAL);
    const int admin = db.add_group("admin");
    assert(admin > 0 && db.groups[admin].gid >= 100 && db.groups[admin].gid < 1000);
    assert(db.next_gid == 1001);
    assert(!db.administrator(alice));
    using Edit = Database::GroupEdit;
    auto edit = [&](const char* list, Edit mode) {
        return db.supplementary(alice, list, strlen(list), mode);
    };
    assert(!edit("admin,1000,admin", Edit::append) && db.administrator(alice));
    assert(!db.groups[staff].contains(alice));
    assert(!edit("admin", Edit::remove) && !db.administrator(alice));
    assert(!edit("admin,root", Edit::replace) && db.groups[0].contains(alice));
    assert(!edit("admin", Edit::replace) && !db.groups[0].contains(alice));
    assert(!edit("", Edit::replace) && !db.administrator(alice));
    for (auto list : {"admin,missing", "admin,", ",staff", "staff,,admin", "4294967295"}) {
        Database candidate;
        assert(candidate.clone_from(db));
        assert(candidate.supplementary(alice, list, strlen(list), Edit::append));
        assert(!db.administrator(alice));
    }
    assert(!db.membership("alice", "admin", true) && db.administrator(alice));
    assert(!db.rename_user("alice", "bob") && db.groups[admin].contains(alice));
    assert(!db.rename_group("staff", "people"));
    assert(db.remove_group("people") == EBUSY);
    assert(db.remove_user("root") == EPERM && db.remove_group("root") == EPERM);
    for (unsigned i = 0; i < 80; ++i) {
        char name[33];
        snprintf(name, sizeof(name), "group%u", i);
        assert(db.add_group(name) >= 0 && !db.membership("bob", name, true));
    }
    Records<uint32_t> groups;
    assert(db.credentials(alice, groups) == 82 && groups.size() == 82 && !db.validate());
    assert(!db.remove_user("bob"));
    const int again = db.add_user("charlie", db.groups[staff].gid, "/home/charlie", "/bin/sh");
    assert(again == alice && db.accounts[again].uid == 1001 && !db.groups[admin].contains(again));
    assert(!db.validate());
    db.accounts[again].uid = 0;
    assert(db.validate() == EEXIST);
    puts("PASS: account identity, monotonic IDs, membership/rename/delete and credential bounds");
}
