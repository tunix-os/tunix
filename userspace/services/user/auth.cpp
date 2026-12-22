// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "auth.hpp"
#include <errno.h>
#include <string.h>

namespace service::users {
namespace {
constexpr uint64_t cache_ns = 300ull * 1000000000;

bool same(const Context& a, const Context& b) {
    return a.uid == b.uid && a.connection == b.connection && a.terminal == b.terminal &&
           a.generation == b.generation && a.login == b.login &&
           a.privileged_login_worker == b.privileged_login_worker;
}

int account_time(const Account& account, int64_t day) {
    const auto* age = account.aging;
    if (age[5] >= 0 && (day < 0 || day >= age[5]))
        return EACCES;
    if (age[0] == 0)
        return -1; // Conversation must change the password before login.
    if (age[0] > 0 && age[2] >= 0) {
        if (day < 0)
            return EACCES;
        const int64_t end = age[0] + age[2];
        if (age[4] >= 0 && day > end + age[4])
            return EACCES;
        if (day > end)
            return -1; // Conversation must change the password before login.
    }
    return 0;
}

void describe_account(const Database& db, unsigned destination, Decision& decision) {
    const int count = db.credentials(unsigned(destination), decision.groups);
    if (count < 0) {
        decision.error = -count;
        return;
    }
    const auto& account = db.accounts[destination];
    decision.uid = account.uid;
    decision.gid = account.gid;
    strcpy(decision.name, account.name);
    strcpy(decision.home, account.home);
    strcpy(decision.shell, account.shell);
}

}

Decision Authenticator::ssh_account(const Database& db, const char* target, int64_t day) {
    Decision decision{};
    decision.revision = db.revision;
    const int slot = db.user(target);
    if (slot < 0 || !db.accounts[slot].uid || !Password::admitted(db.accounts[slot].hash) ||
        account_time(db.accounts[slot], day)) {
        decision.error = EACCES;
        return decision;
    }
    describe_account(db, unsigned(slot), decision);
    return decision;
}

int Authenticator::initialize(unsigned cost) {
    return password_.generate("tunix dummy verification input", dummy_, cost);
}

int Authenticator::password_change_allowed(const Account& account, int64_t day, bool admin) {
    if (admin)
        return 0;
    if (account.aging[1] > 0 && account.aging[0] > 0 &&
        (day < 0 || day < account.aging[0] + account.aging[1]))
        return EPERM;
    return 0;
}

bool Authenticator::administration_allowed(const Database& db, const Context& context,
                                           const RecentAuthentication& recent, uint64_t now,
                                           int64_t day) {
    if (!context.uid)
        return true;
    const int slot = db.user(context.uid);
    return slot >= 0 && context.connection && context.login && context.terminal &&
           context.generation && recent.revision == db.revision && recent.subject == context.uid &&
           same(recent.context, context) && now < recent.until &&
           db.administrator(unsigned(slot)) && Password::admitted(db.accounts[slot].hash) &&
           account_time(db.accounts[slot], day) == 0;
}

Decision Authenticator::authenticate(const Database& db, const Context& context, Purpose purpose,
                                     const char* target, const char* phrase, uint64_t now,
                                     int64_t day, RecentAuthentication* recent) {
    Decision decision{};
    decision.revision = db.revision;
    // A guarded login has already been identified by the seat. Like an SSH
    // conversation, the signed peer has no tty and must verify even uid 0.
    const bool delegated = purpose == Purpose::remote_login || purpose == Purpose::unlock;
    const bool login = purpose == Purpose::login || delegated;
    if (!context.connection || (!delegated && (!context.terminal || !context.generation)) ||
        (purpose == Purpose::login && (context.uid != 0 || !context.privileged_login_worker)) ||
        (!login && !context.login)) {
        decision.error = EPERM;
        return decision;
    }
    if (!login && purpose != Purpose::switch_user && purpose != Purpose::elevate &&
        purpose != Purpose::change_password) {
        decision.error = EINVAL;
        return decision;
    }
    const int destination = db.user(target);
    // su verifies the target; sudo and passwd verify the invoking account.
    const int subject = (purpose == Purpose::elevate || purpose == Purpose::change_password)
                            ? db.user(context.uid)
                            : destination;
    const bool present = subject >= 0 && destination >= 0;
    const bool usable = present && Password::admitted(db.accounts[subject].hash);
    bool authenticated = !login && context.uid == 0 && present;
    if (purpose == Purpose::elevate && usable && recent && recent->revision == db.revision &&
        recent->subject == db.accounts[subject].uid && same(recent->context, context) &&
        now < recent->until)
        authenticated = true;
    if (!authenticated) {
        if (!dummy_[0]) {
            decision.error = EIO;
            return decision;
        }
        const int result = password_.verify(phrase, usable ? db.accounts[subject].hash : dummy_);
        if (result < 0) {
            decision.error = errno ? errno : EIO;
            return decision;
        }
        // Demo images deliberately admit a blank password at the console.
        // Never let that convention authorize a switch by another account.
        // Root and a live sudo timestamp bypass this verification entirely.
        const bool switching = purpose == Purpose::switch_user || purpose == Purpose::elevate;
        authenticated = usable && result == 1 && (!switching || *phrase);
    }
    if (!authenticated) {
        if (recent)
            *recent = {};
        decision.error = EACCES;
        return decision;
    }
    decision.subject = db.accounts[subject].uid;
    const int time = account_time(db.accounts[subject], day);
    if (time > 0 || (time < 0 && purpose != Purpose::change_password)) {
        decision.error = EACCES;
        decision.password_change_required = time < 0;
        return decision;
    }
    if (purpose == Purpose::elevate && !db.administrator(unsigned(subject))) {
        decision.error = EPERM;
        return decision;
    }
    if (purpose == Purpose::change_password && context.uid != 0 &&
        db.accounts[destination].uid != context.uid) {
        decision.error = EPERM;
        return decision;
    }
    if (purpose == Purpose::change_password &&
        (decision.error = password_change_allowed(db.accounts[destination], day, context.uid == 0)))
        return decision;
    // A locked root password prevents direct password login/su, while an admin
    // may still authorize sudo using their own password. Target account expiry
    // remains policy even when its password is not the authentication factor.
    if (db.accounts[destination].aging[5] >= 0 &&
        (day < 0 || day >= db.accounts[destination].aging[5])) {
        decision.error = EACCES;
        return decision;
    }
    describe_account(db, unsigned(destination), decision);
    if (!decision.error && recent && purpose == Purpose::elevate && now <= UINT64_MAX - cache_ns)
        *recent = {context, db.revision, now + cache_ns, decision.subject};
    return decision;
}
}
