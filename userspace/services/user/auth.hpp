// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "database.hpp"

namespace service::users {
enum class Purpose : uint32_t {
    login = 1,
    switch_user,
    elevate,
    change_password,
    remote_login,
    unlock
};

/** Kernel-attested connection context, assembled by the dispatcher. Never
 * populate this from request payloads. Terminal/session values come from pinned
 * descriptors/supervisor records; zero means there is no authenticated session. */
struct Context {
    uint32_t uid = UINT32_MAX;
    uint64_t connection = 0, terminal = 0, generation = 0, login = 0;
    bool privileged_login_worker = false;
};

/** Per-conversation recent-authentication cache. It is not a transferable token.
 * Each successful command still checks current policy and the current store
 * revision. A restart, peer change, account edit or terminal reuse invalidates it.
 */
struct RecentAuthentication {
    Context context{};
    uint64_t revision = 0, until = 0;
    uint32_t subject = UINT32_MAX;
};

/** Authentication decision contains no password hash or borrowed store pointer.
 * Consumers revalidate revision/context before a privileged launch or password
 * commit. Numeric credentials describe the authorized target, not a bearer grant.
 */
struct Decision {
    int error = 0;
    bool password_change_required = false;
    uint64_t revision = 0;
    uint32_t subject = UINT32_MAX, uid = UINT32_MAX, gid = UINT32_MAX;
    Records<uint32_t> groups;
    char name[33]{}, home[257]{}, shell[257]{};
};

/** Stateless policy boundary with private per-worker hash scratch. The caller
 * passes an immutable database snapshot, releases its store lock before hashing,
 * and rechecks that snapshot's revision before consuming the result.
 * @see [Authentication and launch policy](multi-user.md)
 */
class Authenticator {
public:
    /** Check that an account is eligible for remote public-key authentication. */
    static Decision ssh_account(const Database&, const char* target, int64_t utc_day);
    /** Initialize a dummy yescrypt record for uniform unknown/locked handling. */
    int initialize(unsigned cost = 5);
    Decision authenticate(const Database&, const Context&, Purpose, const char* target,
                          const char* phrase, uint64_t monotonic_ns, int64_t utc_day,
                          RecentAuthentication* recent = nullptr);
    /** Password min-age and expiry use shadow days; unset/negative clocks cannot
     * silently waive an enabled time-based rule. */
    /** Current account-control authority, not process credential elevation.
     * Nonroot callers need a successful elevate-purpose conversation bound to
     * this exact peer, revision, login and TTY; every edit rechecks policy. */
    static bool administration_allowed(const Database&, const Context&, const RecentAuthentication&,
                                       uint64_t now, int64_t utc_day);
    static int password_change_allowed(const Account&, int64_t utc_day, bool administrator);

private:
    Password password_;
    char dummy_[Password::maximum_hash]{};
};

/** Check the current account-owned OpenSSH key file outside publication locks. */
bool authorized_ssh_key_at(int trusted_root, const Account&, const char* digest);
bool authorized_ssh_key(const Account&, const char* digest);
}
