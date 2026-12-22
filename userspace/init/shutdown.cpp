// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "shutdown.hpp"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <tunix/power.h>

namespace powerdown {
namespace {
uint64_t now() {
    timespec time{};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

uint64_t deadline(unsigned ms) {
    return now() + uint64_t(ms) * 1000000;
}

void pause(unsigned ms = 25) {
    const timespec interval{0, long(ms) * 1000000};
    nanosleep(&interval, nullptr);
}

bool retired(pid_t pid, uint64_t until) {
    do {
        const auto result = waitpid(pid, nullptr, WNOHANG);
        if (result == pid || (result < 0 && errno == ECHILD))
            return true;
        if (result < 0 && errno != EINTR)
            return false;
        pause();
    } while (now() < until);
    return false;
}

int drain(unsigned operation, unsigned ms) {
    const auto until = deadline(ms);
    int remaining;
    do {
        remaining = tunix_power(operation);
        if (remaining <= 0)
            break;
        pause();
    } while (now() < until);
    return remaining;
}

[[noreturn]] void park() {
    for (;;) {
        const timespec interval{1, 0};
        nanosleep(&interval, nullptr);
    }
}

void await_retirement(unsigned operation, const char* waiting) {
    auto remaining = drain(operation, 8000);
    if (remaining > 0) {
        fputs(waiting, stderr);
        do {
            pause(250);
            remaining = tunix_power(operation);
        } while (remaining > 0);
    }
    if (remaining < 0) {
        perror("shutdown: process drain");
        park();
    }
}
}

void daemons(pid_t supervisor) {
    if (supervisor <= 0)
        return;
    // runsvdir handles HUP by telling its runsv children to finish, including
    // the service finish hooks and log drain. TERM would only end runsvdir.
    if (kill(supervisor, SIGHUP) && errno != ESRCH)
        perror("shutdown: runsvdir");
    const auto until = deadline(3000);
    do {
        while (waitpid(-supervisor, nullptr, WNOHANG) > 0) {
        }
        if (kill(-supervisor, 0) < 0 && errno == ESRCH)
            return;
        pause();
    } while (now() < until);
    fputs("shutdown: daemon grace expired\n", stderr);
}

void users() {
    puts("shutdown: sending TERM to user processes");
    if (!drain(TU_POWER_TERM_USERS, 2000))
        return;
    puts("shutdown: sending KILL to remaining user processes");
    await_retirement(TU_POWER_KILL_USERS, "shutdown: still waiting for user process retirement\n");
}

void child(pid_t pid, bool send_term, unsigned grace_ms) {
    if (pid <= 0)
        return;
    // Normal supervision may have collected the last incarnation already.
    // While in this function PID 1 owns both signaling and reaping.
    pid_t status;
    do {
        status = waitpid(pid, nullptr, WNOHANG);
    } while (status < 0 && errno == EINTR);
    if (status != 0)
        return;
    if (send_term && kill(pid, SIGTERM) && errno == ESRCH)
        return;
    if (retired(pid, deadline(grace_ms)))
        return;
    if (!kill(pid, SIGKILL) || errno == ESRCH)
        retired(pid, deadline(1500));
}

[[noreturn]] void finish() {
    await_retirement(TU_POWER_DRAIN_SERVICES, "shutdown: still waiting for service retirement\n");
    // Process retirement closes descriptors, mappings and device grants. A
    // filesystem may still be completing deferred orphan retirement afterward.
    const auto until = deadline(5000);
    bool reported = false;
    for (;;) {
        tunix_power(TU_POWER_FINISH);
        if (errno != EBUSY && errno != EINTR)
            break;
        if (!reported && now() >= until) {
            fputs("shutdown: waiting for final storage/ACPI admission\n", stderr);
            reported = true;
        }
        pause(reported ? 250 : 25);
    }
    perror("shutdown: final storage/ACPI transition");
    park();
}
}
