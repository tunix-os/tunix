// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

// Included by guest fixtures with a local check() diagnostic. Use a separate
// ordinary process so the supervisor and signed services keep their real UIDs.
class DiscoveryPressure {
    int stop_;
    pid_t child_;

public:
    explicit DiscoveryPressure(uid_t uid) {
        int control[2], ready[2];
        check(!pipe(control) && !pipe(ready), "discovery pressure pipes");
        child_ = fork();
        check(child_ >= 0, "ordinary discovery holder");
        if (!child_) {
            close(control[1]);
            close(ready[0]);
            check(!setuid(uid), "ordinary discovery principal");
            // Keep more ordinary descriptors live than the old system-wide
            // quotas while signed providers start and replace their scopes.
            int scopes[40];
            for (int& fd : scopes) {
                fd = tunix_service_scope(O_CLOEXEC);
                check(fd >= 0, "ordinary scope charge");
            }
            for (unsigned i = 0; i < 72; ++i) {
                char name[16];
                snprintf(name, sizeof(name), "listener%u", i);
                check(tunix_service_listen(scopes[0], name, SOCK_SEQPACKET, 1) >= 0,
                      "ordinary listener charge");
            }
            char byte;
            check(write(ready[1], "r", 1) == 1 && read(control[0], &byte, 1) == 1,
                  "hold discovery objects through replacement");
            _exit(0);
        }
        close(control[0]);
        close(ready[1]);
        stop_ = control[1];
        char byte;
        check(read(ready[0], &byte, 1) == 1, "large ordinary directory ready");
        close(ready[0]);
    }

    ~DiscoveryPressure() {
        int status;
        check(write(stop_, "s", 1) == 1 && waitpid(child_, &status, 0) == child_ && !status,
              "release ordinary discovery objects");
        close(stop_);
    }

    DiscoveryPressure(const DiscoveryPressure&) = delete;
    DiscoveryPressure& operator=(const DiscoveryPressure&) = delete;
};
