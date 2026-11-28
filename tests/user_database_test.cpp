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
    const int staff = db.add_group("staff");
    const int alice = db.add_user("alice", db.groups[staff].gid, "/home/alice", "/usr/bin/zsh");
    assert(staff >= 0 && alice >= 0 && db.accounts[alice].uid == 1000);
    assert(!db.validate());
    assert(db.add_user("alice", 0, "/", "/bin/sh") == -EEXIST);
    assert(db.add_user("../bad", 0, "/", "/bin/sh") == -EINVAL);
    assert(db.add_user("bad", 0, "relative", "/bin/sh") == -EINVAL);
    const int admin = db.add_group("admin");
    assert(!db.administrator(alice));
    assert(!db.membership("alice", "admin", true) && db.administrator(alice));
    assert(!db.rename_user("alice", "bob") && db.groups[admin].contains(alice));
    assert(!db.rename_group("staff", "people"));
    assert(db.remove_group("people") == EBUSY);
    assert(db.remove_user("root") == EPERM && db.remove_group("root") == EPERM);
    for (unsigned i = 0; i < 14; ++i) {
        char name[33];
        snprintf(name, sizeof(name), "group%u", i);
        assert(db.add_group(name) >= 0 && !db.membership("bob", name, true));
    }
    assert(db.add_group("overflow") >= 0);
    assert(db.membership("bob", "overflow", true) == E2BIG);
    uint32_t groups[credential_groups];
    assert(db.credentials(alice, groups) == 16 && !db.validate());
    assert(!db.remove_user("bob"));
    const int again = db.add_user("charlie", db.groups[staff].gid, "/home/charlie", "/bin/sh");
    assert(again == alice && db.accounts[again].uid == 1001 && !db.groups[admin].contains(again));
    assert(!db.validate());
    db.accounts[again].uid = 0;
    assert(db.validate() == EEXIST);
    puts("PASS: account identity, monotonic IDs, membership/rename/delete and credential bounds");
}
