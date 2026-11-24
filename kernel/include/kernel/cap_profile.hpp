#pragma once
#include <tunix/cap_profile.h>
#include <kernel/vfs_image.hpp>

namespace kernel::user {
struct Process;
}

namespace kernel::cap_profile {
/** Registry and address spaces each own a reference. The manifest and payload
 * are immutable after publication; withdrawal only sets revoked. A running
 * caller may borrow its space's reference while checking one operation. */
struct Generation {
    tunix_cap_generation spec{};
    unsigned references = 1;
    bool revoked = false;
    Generation* next = nullptr;

    const uint8_t* hashes() const {
        return reinterpret_cast<const uint8_t*>(this + 1);
    }

    const char* arguments() const {
        return reinterpret_cast<const char*>(hashes() + spec.member_count * 32);
    }

    bool admits(uint32_t effective_uid) const {
        return effective_uid == spec.run_uid && !__atomic_load_n(&revoked, __ATOMIC_ACQUIRE);
    }

    long check(const vfs::Image&, bool entry = false) const;
};

void release(Generation*);
Generation* lookup(const char* name);
long publish(user::Process&, uintptr_t user_spec);
long disable(const char* name);
bool boot_view(user::Process&);
}
