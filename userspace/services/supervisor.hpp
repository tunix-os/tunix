#pragma once
#include <tunix/service.h>

namespace service {
// Initial init-owned supervision: explicit restart, bounded readiness/grace
// periods, no crash loop and no replay of requests with unknown outcomes.
class Supervisor {
public:
    explicit Supervisor(uint32_t role) : role_(role) {}

    ~Supervisor();
    Supervisor(const Supervisor&) = delete;
    Supervisor& operator=(const Supervisor&) = delete;
    int start(unsigned timeout_ms = 2000);
    int stop(unsigned grace_ms = 2000);
    bool collected(int pid, int status); // Integrates init's waitpid(-1) reaper.
    int reap(); // 1 collected, 0 still running, -1 error; status() is waitpid format.

    int scope() const {
        return launch_.scope;
    }

    int pid() const {
        return launch_.pid;
    }

    int status() const {
        return status_;
    }

private:
    uint32_t role_;
    tunix_service_launch launch_{-1, -1, -1, -1, 0, 0, 0};
    int status_ = 0;
    void close_pipes();
};
}
