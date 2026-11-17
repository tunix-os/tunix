#include "database.hpp"
#include <errno.h>
#include <string.h>

namespace service::users {
namespace {
bool text(const char* value, size_t capacity, bool path = false) {
    const size_t size = strnlen(value, capacity);
    if (!size || size == capacity || (path && value[0] != '/'))
        return false;
    for (size_t i = 0; i < size; ++i)
        if (static_cast<unsigned char>(value[i]) < 32 || value[i] == 127 || value[i] == ':')
            return false;
    return true;
}
}

bool Database::name_valid(const char* name) {
    const size_t length = strnlen(name, 33);
    if (!length || length > 32 || !((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
        return false;
    for (size_t i = 1; i < length; ++i)
        if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9') ||
              name[i] == '_' || name[i] == '-'))
            return false;
    return true;
}

int Database::user(const char* name) const {
    for (unsigned i = 0; i < account_capacity; ++i)
        if (accounts[i].used && !strcmp(accounts[i].name, name))
            return int(i);
    return -1;
}

int Database::user(uint32_t uid) const {
    for (unsigned i = 0; i < account_capacity; ++i)
        if (accounts[i].used && accounts[i].uid == uid)
            return int(i);
    return -1;
}

int Database::group(const char* name) const {
    for (unsigned i = 0; i < group_capacity; ++i)
        if (groups[i].used && !strcmp(groups[i].name, name))
            return int(i);
    return -1;
}

int Database::group(uint32_t gid) const {
    for (unsigned i = 0; i < group_capacity; ++i)
        if (groups[i].used && groups[i].gid == gid)
            return int(i);
    return -1;
}

int Database::credentials(unsigned slot, uint32_t (&gids)[credential_groups]) const {
    if (slot >= account_capacity || !accounts[slot].used)
        return -ENOENT;
    gids[0] = accounts[slot].gid;
    unsigned count = 1;
    for (const auto& group : groups) {
        if (!group.used || !group.members[slot] || group.gid == gids[0])
            continue;
        if (count == credential_groups)
            return -E2BIG;
        gids[count++] = group.gid;
    }
    return int(count);
}

bool Database::administrator(unsigned slot) const {
    if (slot >= account_capacity || !accounts[slot].used)
        return false;
    const int admin = group("admin");
    return accounts[slot].uid == 0 ||
           (admin >= 0 && (groups[admin].members[slot] || accounts[slot].gid == groups[admin].gid));
}

int Database::validate() const {
    const int root = user(uint32_t(0));
    if (!revision || next_uid < 1000 || next_gid < 1000 || next_uid == UINT32_MAX ||
        next_gid == UINT32_MAX || root < 0 || strcmp(accounts[root].name, "root") ||
        accounts[root].gid != 0 || group(uint32_t(0)) < 0)
        return EINVAL;
    for (unsigned i = 0; i < account_capacity; ++i) {
        const auto& account = accounts[i];
        if (!account.used)
            continue;
        if (!name_valid(account.name) || account.uid == UINT32_MAX || account.gid == UINT32_MAX ||
            (account.uid >= 1000 && account.uid >= next_uid) || group(account.gid) < 0 ||
            !text(account.home, sizeof(account.home), true) ||
            !text(account.shell, sizeof(account.shell), true) ||
            strnlen(account.description, sizeof(account.description)) ==
                sizeof(account.description) ||
            strnlen(account.hash, sizeof(account.hash)) == sizeof(account.hash))
            return EINVAL;
        for (auto days : account.aging)
            if (days < -1 || days > UINT32_MAX)
                return EINVAL;
        if (account.aging[6] != -1)
            return ENOTSUP;
        for (const char* p = account.description; *p; ++p)
            if (static_cast<unsigned char>(*p) < 32 || *p == 127 || *p == ':')
                return EINVAL;
        for (const char* p = account.hash; *p; ++p)
            if (static_cast<unsigned char>(*p) < 33 || *p == 127 || *p == ':')
                return EINVAL;
        for (unsigned j = i + 1; j < account_capacity; ++j)
            if (accounts[j].used &&
                (accounts[j].uid == account.uid || !strcmp(accounts[j].name, account.name)))
                return EEXIST;
        uint32_t gids[credential_groups];
        if (credentials(i, gids) < 0)
            return E2BIG;
    }
    for (unsigned i = 0; i < group_capacity; ++i) {
        const auto& group = groups[i];
        if (!group.used)
            continue;
        if (!name_valid(group.name) || group.gid == UINT32_MAX ||
            (group.gid >= 1000 && group.gid >= next_gid))
            return EINVAL;
        for (unsigned j = i + 1; j < group_capacity; ++j)
            if (groups[j].used &&
                (groups[j].gid == group.gid || !strcmp(groups[j].name, group.name)))
                return EEXIST;
        for (unsigned j = 0; j < account_capacity; ++j)
            if (group.members[j] && !accounts[j].used)
                return EINVAL;
    }
    return 0;
}

int Database::add_group(const char* name) {
    if (!name_valid(name))
        return -EINVAL;
    if (group(name) >= 0)
        return -EEXIST;
    if (next_gid >= UINT32_MAX - 1)
        return -EOVERFLOW;
    for (unsigned i = 0; i < group_capacity; ++i) {
        if (!groups[i].used) {
            groups[i] = {};
            groups[i].used = true;
            strcpy(groups[i].name, name);
            groups[i].gid = next_gid++;
            return int(i);
        }
    }
    return -ENOSPC;
}

int Database::add_user(const char* name, uint32_t gid, const char* home, const char* shell) {
    if (!name_valid(name) || !text(home, sizeof(Account::home), true) ||
        !text(shell, sizeof(Account::shell), true) || group(gid) < 0)
        return -EINVAL;
    if (user(name) >= 0)
        return -EEXIST;
    if (next_uid >= UINT32_MAX - 1)
        return -EOVERFLOW;
    for (unsigned i = 0; i < account_capacity; ++i) {
        if (!accounts[i].used) {
            auto& account = accounts[i];
            account = {};
            account.used = true;
            account.uid = next_uid++;
            account.gid = gid;
            strcpy(account.name, name);
            strcpy(account.home, home);
            strcpy(account.shell, shell);
            strcpy(account.hash, "!");
            return int(i);
        }
    }
    return -ENOSPC;
}

int Database::remove_user(const char* name) {
    const int slot = user(name);
    if (slot < 0)
        return ENOENT;
    if (accounts[slot].uid < 1000)
        return EPERM;
    for (auto& group : groups)
        group.members[slot] = false;
    explicit_bzero(&accounts[slot], sizeof(Account));
    return 0;
}

int Database::remove_group(const char* name) {
    const int slot = group(name);
    if (slot < 0)
        return ENOENT;
    if (groups[slot].gid < 1000)
        return EPERM;
    for (const auto& account : accounts)
        if (account.used && account.gid == groups[slot].gid)
            return EBUSY;
    groups[slot] = {};
    return 0;
}

int Database::rename_user(const char* before, const char* after) {
    const int slot = user(before);
    if (!name_valid(after))
        return EINVAL;
    if (slot < 0)
        return ENOENT;
    if (accounts[slot].uid < 1000)
        return EPERM;
    if (user(after) >= 0)
        return EEXIST;
    strcpy(accounts[slot].name, after);
    return 0;
}

int Database::rename_group(const char* before, const char* after) {
    const int slot = group(before);
    if (!name_valid(after))
        return EINVAL;
    if (slot < 0)
        return ENOENT;
    if (groups[slot].gid < 1000)
        return EPERM;
    if (group(after) >= 0)
        return EEXIST;
    strcpy(groups[slot].name, after);
    return 0;
}

int Database::membership(const char* name, const char* group_name, bool add) {
    const int account = user(name), target = group(group_name);
    if (account < 0 || target < 0)
        return ENOENT;
    const bool before = groups[target].members[account];
    groups[target].members[account] = add;
    uint32_t gids[credential_groups];
    if (credentials(unsigned(account), gids) < 0) {
        groups[target].members[account] = before;
        return E2BIG;
    }
    return 0;
}
}
