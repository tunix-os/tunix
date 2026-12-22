// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "database.hpp"
#include <errno.h>
#include <limits.h>
#include <string.h>

namespace service::users {
using tunix::accounts::login_min;
using tunix::accounts::system_min;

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

template <class T> int available(Records<T>& records, bool reuse) {
    if (reuse)
        for (size_t i = 0; i < records.size(); ++i)
            if (!records[i].used)
                return int(i);
    const auto slot = records.size();
    if (slot >= INT_MAX)
        return -EOVERFLOW;
    return records.grow(slot + 1) ? int(slot) : -ENOMEM;
}

const tunix::accounts::FixedIdentity* fixed(const char* name) {
    for (const auto& identity : tunix::accounts::fixed_identities)
        if (!strcmp(identity.name, name))
            return &identity;
    return nullptr;
}

// System records stay protected from deletion and renaming. A single pass
// over the snapshot therefore suffices even for sparse imports. The bitmap
// covers precisely the policy interval, independent of the number of logins.
template <class T>
int allocate_id(const Records<T>& rows, uint32_t T::* field,
                const tunix::accounts::FixedIdentity* identity, IdClass kind, uint32_t next,
                uint32_t& result) {
    if (identity && (identity->id < system_min || kind != IdClass::system))
        return EPERM;
    if (kind == IdClass::login) {
        if (next < login_min || next >= UINT32_MAX - 1)
            return EOVERFLOW;
        result = next;
        return 0;
    }

    constexpr auto count = login_min - system_min;
    uint64_t used[(count + 63) / 64]{};
    auto mark = [&](uint32_t id) {
        if (id >= system_min && id < login_min) {
            const auto bit = id - system_min;
            used[bit / 64] |= uint64_t{1} << (bit % 64);
        }
    };
    auto taken = [&](uint32_t id) {
        const auto bit = id - system_min;
        return used[bit / 64] & (uint64_t{1} << (bit % 64));
    };
    for (const auto& row : rows)
        if (row.used)
            mark(row.*field);

    // Fail on an imported collision. A package profile still names the
    // reserved number, so silently substituting another one is unsafe.
    if (identity) {
        if (taken(identity->id))
            return EEXIST;
        result = identity->id;
        return 0;
    }
    // Local services grow downwards, fixed package IDs grow from 100.
    for (const auto& reserved : tunix::accounts::fixed_identities)
        mark(reserved.id);
    for (auto id = login_min; id-- > system_min;) {
        if (!taken(id)) {
            result = id;
            return 0;
        }
    }
    return ENOSPC;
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

int Database::account_slot(bool reuse) {
    return available(accounts, reuse);
}

int Database::group_slot(bool reuse) {
    return available(groups, reuse);
}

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
    return accounts[slot].uid == 0 || (admin >= 0 && (groups[admin].contains(slot) ||
                                                      accounts[slot].gid == groups[admin].gid));
}

namespace {
template <class T, class Compare>
bool unique_sorted(Records<const T*>& entries, size_t count, Compare compare) {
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
    if (!revision || next_uid < login_min || next_gid < login_min || next_uid == UINT32_MAX ||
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
        if (!name_valid(account.name) || account.gid == UINT32_MAX || account.uid >= next_uid ||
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
        if (!name_valid(team.name) || team.gid >= next_gid)
            return EINVAL;
        teams[team_count++] = &team;
        for (auto slot : team.members) {
            if (slot >= accounts.size() || !accounts[slot].used)
                return EINVAL;
            if (team.gid != accounts[slot].gid && ++memberships[slot] > TU_NGROUPS_MAX)
                return E2BIG;
        }
    }
    if (!unique_sorted(users, user_count,
                       [](const Account& a, const Account& b) { return strcmp(a.name, b.name); }) ||
        !unique_sorted(users, user_count,
                       [](const Account& a, const Account& b) {
                           return a.uid == b.uid ? 0 : a.uid < b.uid ? -1 : 1;
                       }) ||
        !unique_sorted(teams, team_count,
                       [](const Group& a, const Group& b) { return strcmp(a.name, b.name); }) ||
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

int Database::add_group(const char* name, IdClass kind) {
    if (!name_valid(name))
        return -EINVAL;
    if (group(name) >= 0)
        return -EEXIST;
    // Plain groupadd from older account tools can provision this policy group.
    if (!strcmp(name, "admin"))
        kind = IdClass::system;
    uint32_t gid;
    if (const auto error = allocate_id(groups, &Group::gid, fixed(name), kind, next_gid, gid))
        return -error;
    const int slot = group_slot();
    if (slot < 0)
        return slot;
    auto& record = groups[slot];
    record = {};
    record.used = true;
    strcpy(record.name, name);
    record.gid = gid;
    if (kind == IdClass::login)
        ++next_gid;
    return slot;
}

int Database::add_user(const char* name, uint32_t gid, const char* home, const char* shell,
                       IdClass kind) {
    const int team = group(gid);
    if (!name_valid(name) || !text(home, sizeof(Account::home), true) ||
        !text(shell, sizeof(Account::shell), true) || team < 0)
        return -EINVAL;
    if (user(name) >= 0)
        return -EEXIST;
    const auto* identity = fixed(name);
    uint32_t uid;
    if (const auto error = allocate_id(accounts, &Account::uid, identity, kind, next_uid, uid))
        return -error;
    // A packaged profile supplies both IDs. Do not provision it against an
    // unrelated primary group, even if an imported group occupies that GID.
    if (identity && (uid != gid || strcmp(groups[team].name, name)))
        return -EINVAL;
    const int slot = account_slot();
    if (slot < 0)
        return slot;
    auto& account = accounts[slot];
    account = {};
    account.used = true;
    account.uid = uid;
    if (kind == IdClass::login)
        ++next_uid;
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
    if (accounts[slot].uid < login_min)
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
    if (groups[slot].gid < login_min)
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
    if (accounts[slot].uid < login_min)
        return EPERM;
    if (user(after) >= 0)
        return EEXIST;
    if (fixed(after))
        return EPERM;
    strcpy(accounts[slot].name, after);
    return 0;
}

int Database::rename_group(const char* before, const char* after) {
    const int slot = group(before);
    if (!name_valid(after))
        return EINVAL;
    if (slot < 0)
        return ENOENT;
    if (groups[slot].gid < login_min)
        return EPERM;
    if (group(after) >= 0)
        return EEXIST;
    if (fixed(after) || !strcmp(after, "admin"))
        return EPERM;
    strcpy(groups[slot].name, after);
    return 0;
}

int Database::supplementary(unsigned slot, const char* list, size_t length, GroupEdit mode) {
    if (slot >= accounts.size() || !accounts[slot].used)
        return ENOENT;
    if (!length && mode != GroupEdit::replace)
        return EINVAL;

    // A single group needs only a scan. For lists, build at most one index
    // per key type, so bulk imports never rescan the database for each name.
    Records<Group*> names, ids;
    bool exhausted = false;
    auto lookup = [&](Group& key, bool numeric) -> Group* {
        auto& index = numeric ? ids : names;
        auto compare = +[](const void* left, const void* right) {
            const auto& a = **static_cast<Group* const*>(left);
            const auto& b = **static_cast<Group* const*>(right);
            return strcmp(a.name, b.name);
        };
        if (numeric)
            compare = +[](const void* left, const void* right) {
                const auto a = (*static_cast<Group* const*>(left))->gid;
                const auto b = (*static_cast<Group* const*>(right))->gid;
                return (a > b) - (a < b);
            };
        if (!index.size()) {
            for (auto& team : groups)
                if (team.used) {
                    if (!index.grow(index.size() + 1)) {
                        exhausted = true;
                        return nullptr;
                    }
                    index[index.size() - 1] = &team;
                }
            qsort(index.begin(), index.size(), sizeof(Group*), compare);
        }
        auto* needle = &key;
        auto* found = static_cast<Group**>(
            bsearch(&needle, index.begin(), index.size(), sizeof(Group*), compare));
        return found ? *found : nullptr;
    };
    if (mode == GroupEdit::replace)
        for (auto& team : groups)
            if (team.used && !team.set(slot, false))
                return ENOMEM;
    if (!length)
        return validate();
    const char* end = list + length;
    const bool bulk = memchr(list, ',', length);
    for (;;) {
        const auto* comma = static_cast<const char*>(memchr(list, ',', end - list));
        const size_t bytes = (comma ? comma : end) - list;
        Group key{};
        if (!bytes || bytes >= sizeof(key.name) || memchr(list, 0, bytes))
            return EINVAL;
        memcpy(key.name, list, bytes);
        const bool numeric = strspn(key.name, "0123456789") == bytes;
        if (numeric) {
            const auto id = strtoul(key.name, nullptr, 10);
            if (id >= UINT32_MAX)
                return EINVAL;
            key.gid = id;
        }
        Group* team;
        if (bulk) {
            team = lookup(key, numeric);
        } else {
            const int index = numeric ? group(key.gid) : group(key.name);
            team = index < 0 ? nullptr : &groups[index];
        }
        if (!team)
            return exhausted ? ENOMEM : ENOENT;
        if (!team->set(slot, mode != GroupEdit::remove && team->gid != accounts[slot].gid))
            return ENOMEM;
        if (!comma)
            return validate();
        list = comma + 1;
    }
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
