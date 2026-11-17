#pragma once
#include <tunix/user_service.h>

namespace service::users {
/** Ephemeral login roster, serialized by the account-control mutex. Identity is
 * the kernel login incarnation, independent of POSIX SID and current effective
 * UID. Init restores live records after provider replacement and retires exact
 * identities after their leaders exit; no PID-only retargeting or per-UID kill.
 */
class Sessions {
public:
    static constexpr unsigned capacity = 128;
    int open(const tunix_user_session&, bool restore = false);
    int close(uint64_t identity);
    bool next(uint64_t after, tunix_user_session&) const;

private:
    tunix_user_session entries_[capacity]{}; ///< Zero identity marks a reusable storage slot.
};
}
