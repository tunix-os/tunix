#pragma once
#include "password.hpp"
#include <stdint.h>
#include <stddef.h>

namespace service::users {
constexpr unsigned account_capacity = 256, group_capacity = 256;
constexpr unsigned credential_groups = 16;

/** Authoritative account record. Never send hash to a client or public file.
 * Slot numbers are store-local; numeric IDs monotonically advance and are not
 * implicitly reused after deletion. Existing process credentials survive edits.
 */
struct Account {
    bool used = false;
    char name[33]{}, description[129]{}, home[257]{}, shell[257]{};
    uint32_t uid = 0, gid = 0;
    char hash[Password::maximum_hash]{};
    // Shadow days: last change, min/max age, warning, inactivity, expiry,
    // reserved. -1 represents an unset field, not an immediately expired ID.
    int64_t aging[7]{-1, -1, -1, -1, -1, -1, -1};
};

/** Membership refers to stable account slots, not borrowed name pointers.
 * Rename changes presentation without changing membership; deletion clears
 * references before a slot can be used by a different identity. */
struct Group {
    bool used = false;
    char name[33]{};
    uint32_t gid = 0;
    bool members[account_capacity]{};
};

/** Bounded value snapshot of the canonical store. The service serializes edits;
 * hash workers receive copies and revalidate the revision before authorizing.
 * Filesystem persistence is a separate boundary, keeping policy tests pure.
 * @see [Account architecture](multi-user.md)
 */
class Database {
public:
    Account accounts[account_capacity]{};
    Group groups[group_capacity]{};
    uint64_t revision = 1;
    uint32_t next_uid = 1000, next_gid = 1000;

    int user(const char*) const;
    int user(uint32_t uid) const;
    int group(const char*) const;
    int group(uint32_t gid) const;
    /** Strict canonical names for newly created local identities. */
    static bool name_valid(const char*);
    /** Validate uniqueness, root identity, monotonic counters, paths, hashes
     * and complete primary/supplementary group bounds before publication. */
    int validate() const;
    /** Allocate an unused ID and slot. Creation never sets a password. */
    int add_user(const char* name, uint32_t gid, const char* home, const char* shell);
    int add_group(const char* name);
    int remove_user(const char* name);
    int remove_group(const char* name);
    int rename_user(const char* before, const char* after);
    int rename_group(const char* before, const char* after);
    int membership(const char* user, const char* group, bool add);
    /** Exact unique credential list, including the primary GID once. */
    int credentials(unsigned user, uint32_t (&gids)[credential_groups]) const;
    bool administrator(unsigned user) const;
};
}
