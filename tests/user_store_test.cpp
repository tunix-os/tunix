// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/user/store.hpp"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace {
std::string read(const std::string& path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void write(const std::string& path, const std::string& text, mode_t mode = 0644) {
    std::ofstream file(path);
    file << text;
    file.close();
    assert(file.good() && !chmod(path.c_str(), mode));
}
}

int main() {
    using namespace service::users;
    char path[] = "/tmp/tunix-user-store-XXXXXX";
    assert(mkdtemp(path));
    const std::string etc(path);
    write(etc + "/passwd",
          "root:x:0:0:root:/root:/bin/sh\nold:x:1234:1234:Existing:/home/old:/bin/sh\n");
    write(etc + "/group", "root:x:0:\nold:x:1234:old\n");
    write(etc + "/shadow",
          "root:!:::::::\nold:existing-locked-or-supported-hash:20000:0:99999:7:::\n", 0600);
    auto db = std::make_unique<Database>();
    auto loaded = std::make_unique<Database>();
    {
        const auto empty = etc + "/empty";
        assert(!mkdir(empty.c_str(), 0700));
        Store bootstrap;
        Database fresh;
        assert(!bootstrap.open(empty.c_str(), getuid()) && !bootstrap.load(fresh));
        for (const auto& fixed : tunix::accounts::fixed_identities) {
            if (fixed.executable)
                continue;
            const int user = fresh.user(fixed.name), group = fresh.group(fixed.name);
            assert(user >= 0 && group >= 0 && fresh.accounts[user].uid == fixed.id &&
                   fresh.accounts[user].gid == fixed.id && fresh.groups[group].gid == fixed.id &&
                   !strcmp(fresh.accounts[user].hash, "!"));
        }
        assert(fresh.next_uid == 1000 && fresh.next_gid == 1000);
    }
    {
        // A canonical v1 store can have legacy core-range SSH and a login-
        // range admin group. Neither a load nor a subsequent edit renumbers
        // them or reclaims the same ID from someone else's imported account.
        const auto legacy = etc + "/old-system";
        assert(!mkdir(legacy.c_str(), 0700) && !mkdir((legacy + "/tunix-users").c_str(), 0700));
        write(legacy + "/tunix-users/accounts",
              "tunix-accounts:1:7:1000:1002\n"
              "p:root:x:0:0::/root:/bin/sh\np:sshd:x:9:9::/:/sbin/nologin\n"
              "p:other:x:101:999::/:/sbin/nologin\n"
              "g:root:x:0:\ng:sshd:x:9:\ng:other:x:999:\ng:admin:x:1001:\n"
              "s:root:!:::::::\ns:sshd:!:::::::\ns:other:!:::::::\n",
              0600);
        Store migration;
        Database imported;
        assert(!migration.open(legacy.c_str(), getuid()) && !migration.load(imported));
        assert(imported.add_user("sshd-auth", 999, "/", "/bin/sh", IdClass::system) == -EEXIST);
        const int group = imported.add_group("daemon", IdClass::system);
        assert(group >= 0 && imported.groups[group].gid == 998);
        const int user = imported.add_user("daemon", 998, "/", "/sbin/nologin", IdClass::system);
        assert(user >= 0 && imported.accounts[user].uid == 999);
        ++imported.revision;
        int error = 0;
        assert(migration.commit(imported, error) == Store::Commit::complete && !error);
        assert(!migration.load(imported) && imported.user("sshd") == imported.user(9u) &&
               imported.group("admin") == imported.group(1001u));
        assert(imported.next_uid == 1000 && imported.next_gid == 1002);
        puts("PASS: account bootstrap, sparse imports and legacy numeric ownership");
    }
    {
        Store store;
        assert(!store.open(path, getuid()));
        assert(!store.load(*db));
        assert(!db->validate() && db->accounts[db->user("old")].uid == 1234);
        assert(db->accounts[db->user("old")].aging[0] == 20000 && db->next_uid == 1235);
        assert(!strcmp(db->accounts[db->user("old")].hash, "existing-locked-or-supported-hash"));
        assert(read(etc + "/passwd").find("existing-locked") == std::string::npos);
        struct stat info{};
        assert(!stat((etc + "/shadow").c_str(), &info) && (info.st_mode & 0777) == 0600);
        assert(!stat((etc + "/tunix-users/accounts").c_str(), &info) &&
               (info.st_mode & 0777) == 0600);
        const int group = db->add_group("admin");
        const int user =
            db->add_user("alice", db->groups[group].gid, "/home/alice", "/usr/bin/zsh");
        assert(group >= 0 && user >= 0);
        ++db->revision;
        int error = 0;
        assert(store.commit(*db, error) == Store::Commit::complete && !error);
        const std::string canonical = read(etc + "/tunix-users/accounts");
        db->accounts[user].uid = 0;
        assert(store.commit(*db, error) == Store::Commit::unchanged && error);
        assert(read(etc + "/tunix-users/accounts") == canonical);
        db->accounts[user].uid = 1235;
        // Force failure AFTER canonical publication, before public projections.
        // The result must distinguish it from a mutation with no effects.
        assert(!mkdir((etc + "/.passwd.tunix-new").c_str(), 0700));
        assert(!db->rename_user("alice", "renamed"));
        ++db->revision;
        assert(store.commit(*db, error) == Store::Commit::repair_required && error);
        assert(read(etc + "/passwd").find("alice:") != std::string::npos);
        assert(!rmdir((etc + "/.passwd.tunix-new").c_str()));
    }
    {
        Store reopened;
        assert(!reopened.open(path, getuid()) && !reopened.load(*loaded));
        assert(loaded->revision == db->revision && loaded->user("alice") < 0 &&
               loaded->user("renamed") >= 0);
        assert(read(etc + "/passwd").find("renamed:") != std::string::npos);
        assert(loaded->accounts[loaded->user("old")].aging[2] == 99999);
        // Public files are projections after the initial import. A stale edit
        // cannot override the private canonical credentials on the next load.
        write(etc + "/passwd", "attacker:x:0:0::/:/bin/sh\n");
        assert(!reopened.load(*loaded) && loaded->user("attacker") < 0);
        assert(read(etc + "/passwd").find("attacker") == std::string::npos);

        const int team = loaded->add_group("large-team");
        assert(team >= 0);
        const std::string long_path = "/" + std::string(255, 'x');
        for (unsigned i = 0; i < 6600; ++i) {
            char name[33];
            snprintf(name, sizeof(name), "person%08uabcdefghijklmnopqr", i);
            const int slot = loaded->add_user(name, 0, long_path.c_str(), long_path.c_str());
            assert(slot >= 0 && loaded->groups[team].set(unsigned(slot), true));
            memset(loaded->accounts[slot].description, 'y', 128);
            if (i < 320) {
                char group[33];
                snprintf(group, sizeof(group), "team%u", i);
                assert(loaded->add_group(group) >= 0);
            }
        }
        assert(!loaded->validate());
        ++loaded->revision;
        Database snapshot;
        assert(snapshot.clone_from(*loaded));
        assert(!snapshot.remove_user("person00006599abcdefghijklmnopqr"));
        assert(loaded->user("person00006599abcdefghijklmnopqr") >= 0);
        int error = 0;
        assert(reopened.commit(*loaded, error) == Store::Commit::complete && !error);
        assert(std::filesystem::file_size(etc + "/tunix-users/accounts") > 4 * 1024 * 1024);
        assert(read(etc + "/group").size() > 65536);
        assert(!reopened.load(snapshot));
        const int last = snapshot.user("person00006599abcdefghijklmnopqr");
        assert(last >= 0 && snapshot.group("team319") >= 0 &&
               snapshot.groups[snapshot.group("large-team")].contains(unsigned(last)));
        const auto legacy = etc + "/legacy";
        assert(!mkdir(legacy.c_str(), 0700));
        for (const char* name : {"passwd", "group", "shadow"})
            assert(std::filesystem::copy_file(etc + "/" + name, legacy + "/" + name));
        Store importer;
        assert(!importer.open(legacy.c_str(), getuid()) && !importer.load(snapshot));
        const int imported = snapshot.user("person00006599abcdefghijklmnopqr");
        assert(imported >= 0 && snapshot.group("team319") >= 0 &&
               snapshot.groups[snapshot.group("large-team")].contains(unsigned(imported)));
        puts("PASS: large canonical store, sparse membership, clone and reopen");
    }
    assert(!chmod((etc + "/tunix-users/accounts").c_str(), 0644));
    {
        Store bad;
        assert(!bad.open(path, getuid()) && bad.load(*loaded) == EPERM);
    }
    assert(!chmod((etc + "/tunix-users/accounts").c_str(), 0600));
    write(etc + "/tunix-users/accounts",
          "tunix-accounts:1:2:1000:1000\np:root:x:0:0::/:/bin/sh\ng:root:x:0:\n", 0600);
    {
        const auto revision = loaded->revision;
        Store bad;
        assert(!bad.open(path, getuid()) && bad.load(*loaded) == EINVAL);
        assert(loaded->revision == revision && loaded->group("team319") >= 0);
    }
    std::filesystem::remove_all(etc);
    puts(
        "PASS: canonical accounts, existing import, shadow aging/privacy, commit recovery and projection repair");
}
