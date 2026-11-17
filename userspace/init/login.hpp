#pragma once
#include "../services/supervisor.hpp"
#include <stdint.h>

namespace login {
/** Init-owned login lifecycle. Passwords stay in the worker/user-srv; init
 * retains only exact process identities and connection directories. */
class Manager {
public:
    Manager() : users_(TU_ROLE_USER), storage_(TU_ROLE_STORAGE) {}

    bool start(int nic, int compatibility);
    void collected(int pid, int status);
    void tick();

private:
    service::Supervisor users_, storage_;
    uint64_t storage_retry_ = 0;
    unsigned storage_attempts_ = 0;
    bool storage_running_ = false;

    struct Console {
        int child = -1;
        uint64_t incarnation = 0, retry = 0;
    } consoles_[4]{};

    int nic_ = -1, compatibility_ = -1;
    uint64_t retry_ = 0;
    unsigned attempts_ = 0;
    bool managed_ = false, running_ = false, autologin_ = false, configured_ = false;
    void spawn(unsigned);
    void restore(unsigned);
    void retire(uint64_t);
};
}
