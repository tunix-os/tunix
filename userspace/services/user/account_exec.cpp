// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "account_exec.hpp"
#include "auth.hpp"
#include <tunix.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace service::users {
int review_account_exec(const tunix_login_peer& connection, const tunix_service_peer& stamped,
                        uint64_t serial, tunix_account_review& peer) {
    if (stamped.flags || stamped.role || !stamped.image ||
        stamped.incarnation != connection.process || connection.uid != connection.real_uid)
        return EPERM;
    peer.version = TUNIX_ACCOUNT_EXEC_VERSION;
    peer.size = sizeof(peer);
    peer.process = stamped.incarnation;
    peer.image = stamped.image;
    peer.pid = connection.pid;
    peer.serial = serial;
    const auto rc = tunix_syscall6(TU_LOGIN_CONTROL, TU_LOGIN_REVIEW, uintptr_t(&peer), 0, 0, 0, 0);
    if (rc < 0)
        return int(-rc);
    if (peer.uid != connection.uid || peer.login != connection.login.identity || !peer.login ||
        peer.terminal != connection.terminal || peer.foreground != connection.generation ||
        !peer.session)
        return ESTALE;
    return 0;
}

int approve_account_exec(const tunix_account_review& peer, const Decision& decision) {
    tunix_account_approval grant{};
    grant.review = peer;
    grant.uid = decision.uid;
    grant.gid = decision.gid;
    grant.groups = uintptr_t(decision.groups.begin());
    grant.group_count = decision.groups.size();
    strcpy(grant.home, decision.home);
    strcpy(grant.shell, decision.shell);
    return int(-tunix_syscall6(TU_LOGIN_CONTROL, TU_LOGIN_APPROVE, uintptr_t(&grant), 0, 0, 0, 0));
}

// Record the policy outcome, not a claim that the target ran or exited.
// Never record arguments, environment, password material or untrusted text.
void audit_account_exec(const tunix_account_review& peer, unsigned flags,
                        const tunix_user_reply& reply) {
    const int fd = open("/var/log/account.log",
                        O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0)
        return;
    struct stat info{};
    if (!fstat(fd, &info) && S_ISREG(info.st_mode) && !info.st_uid && !(info.st_mode & 0077) &&
        info.st_nlink == 1) {
        const char* action = peer.serial             ? (peer.purpose == TU_USER_SU ? "su" : "sudo")
                             : flags == TU_USER_LIST ? "list"
                             : flags == TU_USER_FORGET     ? "forget"
                             : flags == TU_USER_FORGET_ALL ? "forget-all"
                                                           : "validate";
        char line[384];
        const int n = snprintf(
            line, sizeof(line),
            "time=%lld action=%s login=%llu uid=%u session=%llu tty=%llu process=%llu "
            "command=%llu:%llu target=%u request=%llu revision=%llu admission=%d\n",
            (long long)time(nullptr), action, (unsigned long long)peer.login, peer.uid,
            (unsigned long long)peer.session, (unsigned long long)peer.terminal,
            (unsigned long long)peer.process, (unsigned long long)peer.device,
            (unsigned long long)peer.inode, reply.error || !peer.serial ? UINT32_MAX : reply.uid,
            (unsigned long long)peer.serial, (unsigned long long)reply.revision, reply.error);
        if (n > 0 && size_t(n) < sizeof(line))
            (void)write(fd, line, n);
    }
    close(fd);
}
}
