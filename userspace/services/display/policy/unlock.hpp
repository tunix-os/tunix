// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "handoff.hpp"
#include "../../user/client.hpp"
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <tunix/greeter.h>
#include <tunix/internal/account_ids.hpp>
#include <tunix/jit.h>

namespace tunix::display::policy {

// The same unprivileged program displays a boot login or an unlock prompt.
// It receives no discovery descriptor or rights to authenticate a password.
inline pid_t launch_greeter(int control, int conversation) {
    const auto child = fork();
    if (!child) {
        constexpr auto id = tunix::accounts::core::greeter;
        const int policy = fcntl(control, F_DUPFD_CLOEXEC, 8);
        const int dialog = fcntl(conversation, F_DUPFD_CLOEXEC, 8);
        if (policy < 0 || dialog < 0 || dup2(policy, 3) != 3 || dup2(dialog, 4) != 4 ||
            close_range(5, UINT32_MAX, 0) || close_range(0, 2, 0) || setgroups(0, nullptr) ||
            setresgid(id, id, id) || setresuid(id, id, id) || tunix_jit_disable())
            _exit(1);
        execl("/usr/libexec/tunix-greeter", "tunix-greeter", nullptr);
        _exit(1);
    }
    return child;
}

inline bool check_unlock(int dialog, tunix_seat_guard& seat) {
    tunix_greeter_prompt prompt{TU_GREETER_SECRET, TUNIX_USER_PASSWORD, {}};
    snprintf(prompt.label, sizeof(prompt.label), "Unlock %s: ", seat.login.name);
    for (;;) {
        if (send(dialog, &prompt, sizeof(prompt), MSG_NOSIGNAL) != sizeof(prompt))
            return false;
        tunix_user_request request{};
        request.operation = TU_USER_UNLOCK;
        request.revision = seat.serial;
        ssize_t n;
        do {
            n = recv(dialog, request.password, sizeof(request.password), MSG_TRUNC);
        } while (n < 0 && errno == EINTR);
        if (n <= 0 || size_t(n) > sizeof(request.password) || request.password[n - 1] ||
            memchr(request.password, 0, n - 1)) {
            explicit_bzero(&request, sizeof(request));
            return false;
        }

        // Pin the account provider per attempt. A disconnect never replays
        // a password, even if approval arrived before the reply was lost.
        ::service::users::Client accounts;
        tunix_user_reply reply{};
        const int scope = tunix_seat_guard_control(TU_GUARD_AUTH, &seat);
        const bool ok = scope >= 0 && !accounts.connect(scope) && !accounts.call(request, reply) &&
                        !reply.error && reply.session == seat.serial;
        explicit_bzero(&request, sizeof(request));
        if (scope >= 0)
            close(scope);
        if (ok)
            return true;

        const tunix_greeter_prompt failed{TU_GREETER_NOTICE, 0, "Unlock failed. Try again."};
        if (send(dialog, &failed, sizeof(failed), MSG_NOSIGNAL) != sizeof(failed))
            return false;
    }
}

// A failure with a live guard always returns to init's protected recovery.
// Never retry a timeout as though the previous output had been retired.
inline bool unlock_login(int scope, Handoff* session,
                         tunix_lock_request style = {'L', TU_LOCK_CONSOLE, 0}) {
    tunix_seat_guard seat{};
    if (tunix_seat_guard_control(session ? TU_GUARD_BEGIN : TU_GUARD_RECOVER, nullptr) ||
        tunix_seat_guard_control(TU_GUARD_INSPECT, &seat))
        return false;
    if (session && !session->suspend())
        return false;
    int pair[2], dialog[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair))
        return false;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, dialog)) {
        close(pair[0]);
        close(pair[1]);
        return false;
    }
    const auto child = launch_greeter(pair[1], dialog[1]);
    close(pair[1]);
    close(dialog[1]);
    Handoff greeter(scope, pair[0]);
    bool accepted = false;
    int status = -1;
    if (child > 0) {
        if (greeter.expect('e') && greeter.launch_unlock(child) &&
            (style.layout == TU_LOCK_CONSOLE ||
             send(dialog[0], &style, sizeof(style), MSG_NOSIGNAL) == sizeof(style))) {
            // The greeter acknowledges only after covering every output.
            // A departed compositor cannot dismiss the lock.
            if (session)
                session->covered();
            accepted = check_unlock(dialog[0], seat);
        }
        const char done = TU_GREETER_FINISH;
        if (!accepted || send(dialog[0], &done, 1, MSG_NOSIGNAL) != 1)
            kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
    }
    close(pair[0]);
    close(dialog[0]);
    greeter.stop_delivery();
    return accepted && WIFEXITED(status) && !WEXITSTATUS(status) &&
           !tunix_seat_guard_control(TU_GUARD_RELEASE, &seat);
}

}
