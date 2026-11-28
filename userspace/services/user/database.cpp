#include "database.hpp"
#include <errno.h>
#include <limits.h>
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

namespace {
template<class T> int available(Records<T>& records, bool reuse) {
    if (reuse)
        for (size_t i = 0; i < records.size(); ++i)
            if (!records[i].used)
                return int(i);
    const auto slot = records.size();
    if (slot >= INT_MAX)
        return -EOVERFLOW;
    return records.grow(slot + 1) ? int(slot) : -ENOMEM;
}
}

size_t Group::lower_bound(unsigned slot) const {
    size_t first = 0, last = members.size();
    while (first < last) {
        const auto mid = first + (last - first) / 2;
        if (members[mid] < slot)
            first = mid + 1;
        else
            last = mid;
    }
    return first;
}

bool Group::contains(unsigned slot) const {
    const auto index = lower_bound(slot);
    return index < members.size() && members[index] == slot;
}

bool Group::set(unsigned slot, bool member) {
    const auto index = lower_bound(slot), count = members.size();
    const bool present = index < count && members[index] == slot;
    if (present == member)
        return true;
    if (member) {
        if (!members.grow(count + 1))
            return false;
        auto* values = members.begin();
        memmove(values + index + 1, values + index, (count - index) * sizeof(*values));
        values[index] = slot;
    } else {
        auto* values = members.begin();
        memmove(values + index, values + index + 1, (count - index - 1) * sizeof(*values));
        members.pop_back();
    }
    return true;
}

int Database::account_slot(bool reuse) { return available(accounts, reuse); }
int Database::group_slot(bool reuse) { return available(groups, reuse); }

bool Database::clone_from(const Database& source) {
    Database copy;
    copy.revision = source.revision;
    copy.next_uid = source.next_uid;
    copy.next_gid = source.next_gid;
    if (!copy.accounts.grow(source.accounts.size()) || !copy.groups.grow(source.groups.size()))
        return false;
    for (size_t i = 0; i < source.accounts.size(); ++i)
        copy.accounts[i] = source.accounts[i];
    for (size_t i = 0; i < source.groups.size(); ++i) {
        const auto& old = source.groups[i];
        auto& entry = copy.groups[i];
        entry.used = old.used;
        entry.gid = old.gid;
        memcpy(entry.name, old.name, sizeof(entry.name));
        if (!entry.members.grow(old.members.size()))
            return false;
        if (old.members.size())
            memcpy(entry.members.begin(), old.members.begin(),
                   old.members.size() * sizeof(unsigned));
    }
    *this = static_cast<Database&&>(copy);
    return true;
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
    for (unsigned i = 0; i < accounts.size(); ++i)
        if (accounts[i].used && !strcmp(accounts[i].name, name))
            return int(i);
    return -1;
}

int Database::user(uint32_t uid) const {
    for (unsigned i = 0; i < accounts.size(); ++i)
        if (accounts[i].used && accounts[i].uid == uid)
            return int(i);
    return -1;
}

int Database::group(const char* name) const {
    for (unsigned i = 0; i < groups.size(); ++i)
        if (groups[i].used && !strcmp(groups[i].name, name))
            return int(i);
    return -1;
}

int Database::group(uint32_t gid) const {
    for (unsigned i = 0; i < groups.size(); ++i)
        if (groups[i].used && groups[i].gid == gid)
            return int(i);
    return -1;
}

int Database::credentials(unsigned slot, Records<uint32_t>& gids) const {
    if (slot >= accounts.size() || !accounts[slot].used)
        return -ENOENT;
    Records<uint32_t> prepared;
    if (!prepared.grow(1))
        return -ENOMEM;
    prepared[0] = accounts[slot].gid;
    for (const auto& group : groups) {
        if (!group.used || !group.contains(slot) || group.gid == prepared[0])
            continue;
        const auto count = prepared.size();
        if (count == TU_NGROUPS_MAX)
            return -E2BIG;
        if (!prepared.grow(count + 1))
            return -ENOMEM;
        prepared[count] = group.gid;
    }
    gids = static_cast<Records<uint32_t>&&>(prepared);
    return int(gids.size());
}

bool Database::administrator(unsigned slot) const {
    if (slot >= accounts.size() || !accounts[slot].used)
        return false;
    const int admin = group("admin");
    return accounts[slot].uid == 0 ||
           (admin >= 0 && (groups[admin].contains(slot) || accounts[slot].gid == groups[admin].gid));
}

namespace {
template<class T, class Compare> bool unique_sorted(Records<const T*>& entries, size_t count, Compare compare) {
    if (count < 2)
        return true;
    auto order = +[](const void* left, const void* right) {
        return Compare{}(**static_cast<const T* const*>(left),
                         **static_cast<const T* const*>(right));
    };
    qsort(entries.begin(), count, sizeof(const T*), order);
    for (size_t i = 1; i < count; ++i)
        if (!compare(*entries[i - 1], *entries[i]))
            return false;
    return true;
}
}
int Database::validate() const {
    const int root = user(uint32_t(0));
    if (!revision || next_uid < 1000 || next_gid < 1000 || next_uid == UINT32_MAX ||
        next_gid == UINT32_MAX || root < 0 || strcmp(accounts[root].name, "root") ||
        accounts[root].gid != 0 || group(uint32_t(0)) < 0)
        return EINVAL;
    Records<const Account*> users;
    Records<const Group*> teams;
    Records<unsigned> memberships;
    if (!users.grow(accounts.size()) || !teams.grow(groups.size()) ||
        !memberships.grow(accounts.size()))
        return ENOMEM;
    size_t user_count = 0, team_count = 0;
    for (unsigned i = 0; i < accounts.size(); ++i) {
        const auto& account = accounts[i];
        if (!account.used)
            continue;
        if (!name_valid(account.name) || account.uid == UINT32_MAX || account.gid == UINT32_MAX ||
            (account.uid >= 1000 && account.uid >= next_uid) ||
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
        users[user_count++] = &account;
        memberships[i] = 1; // Primary GID is included in the credential record.
    }
    for (const auto& team : groups) {
        if (!team.used)
            continue;
        if (!name_valid(team.name) || team.gid == UINT32_MAX ||
            (team.gid >= 1000 && team.gid >= next_gid))
            return EINVAL;
        teams[team_count++] = &team;
        for (auto slot : team.members) {
            if (slot >= accounts.size() || !accounts[slot].used)
                return EINVAL;
            if (team.gid != accounts[slot].gid && ++memberships[slot] > TU_NGROUPS_MAX)
                return E2BIG;
        }
    }
    if (!unique_sorted(users, user_count, [](const Account& a, const Account& b) {
            return strcmp(a.name, b.name);
        }) ||
        !unique_sorted(users, user_count, [](const Account& a, const Account& b) {
            return a.uid == b.uid ? 0 : a.uid < b.uid ? -1 : 1;
        }) ||
        !unique_sorted(teams, team_count, [](const Group& a, const Group& b) {
            return strcmp(a.name, b.name);
        }) ||
        !unique_sorted(teams, team_count, [](const Group& a, const Group& b) {
            return a.gid == b.gid ? 0 : a.gid < b.gid ? -1 : 1;
        }))
        return EEXIST;
    for (size_t i = 0; i < user_count; ++i) {
        const auto* account = users[i];
        size_t first = 0, last = team_count;
        while (first < last) {
            const auto mid = first + (last - first) / 2;
            if (teams[mid]->gid < account->gid)
                first = mid + 1;
            else
                last = mid;
        }
        if (first == team_count || teams[first]->gid != account->gid)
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
    const int slot = group_slot();
    if (slot < 0)
        return slot;
    auto& record = groups[slot];
    record = {};
    record.used = true;
    strcpy(record.name, name);
    record.gid = next_gid++;
    return slot;
}

int Database::add_user(const char* name, uint32_t gid, const char* home, const char* shell) {
    if (!name_valid(name) || !text(home, sizeof(Account::home), true) ||
        !text(shell, sizeof(Account::shell), true) || group(gid) < 0)
        return -EINVAL;
    if (user(name) >= 0)
        return -EEXIST;
    if (next_uid >= UINT32_MAX - 1)
        return -EOVERFLOW;
    const int slot = account_slot();
    if (slot < 0)
        return slot;
    auto& account = accounts[slot];
    account = {};
    account.used = true;
    account.uid = next_uid++;
    account.gid = gid;
    strcpy(account.name, name);
    strcpy(account.home, home);
    strcpy(account.shell, shell);
    strcpy(account.hash, "!");
    return slot;
}

int Database::remove_user(const char* name) {
    const int slot = user(name);
    if (slot < 0)
        return ENOENT;
    if (accounts[slot].uid < 1000)
        return EPERM;
    for (auto& group : groups)
        group.set(unsigned(slot), false);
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
    auto& team = groups[target];
    if (add && !team.contains(unsigned(account)) && team.gid != accounts[account].gid) {
        unsigned count = 1;
        for (const auto& group : groups)
            if (group.used && group.gid != accounts[account].gid &&
                group.contains(unsigned(account)) && ++count == TU_NGROUPS_MAX)
                return E2BIG;
    }
    return team.set(unsigned(account), add) ? 0 : ENOMEM;
}
}
