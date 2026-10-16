#pragma once
#include <stdint.h>
#include <tunix/abi.h>

namespace kernel::security {
constexpr unsigned max_groups = 16;

struct Ids {
    uint32_t real = 0, effective = 0, saved = 0;

    bool contains(uint32_t id) const {
        return id == real || id == effective || id == saved;
    }
};

// Value snapshot: no pointers or mutable lifetime outside the process lock.
struct Credentials {
    Ids user, group;
    unsigned group_count = 0;
    uint32_t groups[max_groups]{};

    bool member(uint32_t gid) const {
        if (group.effective == gid)
            return true;
        for (unsigned i = 0; i < group_count; ++i)
            if (groups[i] == gid)
                return true;
        return false;
    }

    bool allows(uint32_t mode, uint32_t uid, uint32_t gid, unsigned requested) const {
        if (user.effective == 0)
            return !(requested & 1) || (mode & TU_S_IFMT) == TU_S_IFDIR || (mode & 0111);
        const unsigned shift = user.effective == uid ? 6 : member(gid) ? 3 : 0;
        return ((mode >> shift) & requested) == requested;
    }

    bool may_signal(const Credentials& target) const {
        return user.effective == 0 || user.real == target.user.real ||
               user.real == target.user.saved || user.effective == target.user.real ||
               user.effective == target.user.saved;
    }
};
}
