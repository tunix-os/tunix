// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/service.h>

namespace service {
/**
 * Private provider supervision: explicit restart, bounded readiness/grace
 * periods, no crash loop and no replay of requests with unknown outcomes.
 *
 * Owner of controlled launch supervision handles and collected child status.
 * The caller needs compiled launch authority; this is not a general service
 * manager for arbitrary third-party binaries. scope() borrows connection authority,
 * not name-publication or device authority. Coordinate all reaping with this owner.
 * @see [Subsystem contract](service-identity.md)
 */
class Supervisor {
public:
    explicit Supervisor(uint32_t role) : role_(role) {}

    ~Supervisor();
    Supervisor(const Supervisor&) = delete;
    Supervisor& operator=(const Supervisor&) = delete;
    int start(unsigned timeout_ms = 2000, int user_scope = -1, int device_index = -1);
    int stop(unsigned grace_ms = 2000);

    /** Close control pipes so the owned provider can drain and exit. */
    void request_stop() {
        close_pipes();
    }

    bool collected(int pid, int status); // Integrates init's waitpid(-1) reaper.
    int reap(); // 1 collected, 0 still running, -1 error; status() is waitpid format.

    int scope() const {
        return launch_.scope;
    }

    /// Poll the borrowed stop writer with events=0 for provider exit (POLLERR).
    /// A closed pipe is a reason to reap, not proof that the child has retired.
    int monitor() const {
        return launch_.stop;
    }

    /// Identity returned by the last ready launch, zero without a live child.
    uint64_t instance() const {
        return launch_.pid > 0 ? launch_.instance : 0;
    }

    int pid() const {
        return launch_.pid;
    }

    int status() const {
        return status_;
    }

private:
    uint32_t role_; ///< Compiled launch selector, not authority by itself.
    tunix_service_launch launch_{-1, -1, -1, -1, 0, 0, 0};
    int status_ = 0; ///< Last collected waitpid status, not a live-health measurement.
    void close_pipes();
};

/** Monotonic backoff for independent providers. Restart only through the
 * retained scope. Never substitute a new device or unverified executable. */
class Retry {
    uint64_t after{}, previous{};
    unsigned delay{};

public:
    /// Claim the next retry when the old child was collected and the delay elapsed.
    bool due(const Supervisor& child);
    /// poll() timeout in milliseconds, or -1 while watching a running child.
    int timeout(const Supervisor& child) const;
};
}
