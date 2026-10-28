#include "user_internal.hpp"

namespace kernel::user {
security::Credentials credentials(Process& p) {
    LockedIrq guard(p.authority_lock);
    return p.credentials;
}

bool capability_mode(Process& p) {
    LockedIrq guard(p.authority_lock);
    return p.capability_mode;
}

long credential_syscall(int operation, uint64_t a, uint64_t b, uint64_t c) {
    auto& p = *current_task()->process;
    const bool changes = operation == TU_CAP_ENTER || operation == TU_SETUID ||
                         operation == TU_SETGID || operation == TU_SETRESUID ||
                         operation == TU_SETRESGID || operation == TU_SETGROUPS ||
                         (operation == TU_PRCTL && a == TU_PR_SET_NO_NEW_PRIVS);

    struct ImageLock {
        Process& p;
        bool held = false;

        ~ImageLock() {
            if (held)
                p.image_lock.unlock();
        }
    } image{p};

    if (changes) {
        if (!vfs::lock(p.image_lock))
            return -TU_EINTR;
        image.held = true;
    }
    if (operation == TU_PRCTL) {
        if (c || (a != TU_PR_SET_NO_NEW_PRIVS && a != TU_PR_GET_NO_NEW_PRIVS))
            return -TU_EINVAL;
        LockedIrq guard(p.authority_lock);
        if (a == TU_PR_SET_NO_NEW_PRIVS) {
            if (b != 1)
                return -TU_EINVAL;
            p.no_new_privileges = true;
            return 0;
        }
        return b ? -TU_EINVAL : long(p.no_new_privileges);
    }
    if (operation == TU_CAP_ENTER) {
        LockedIrq guard(p.authority_lock);
        p.capability_mode = true;
        return 0;
    }
    if (operation == TU_CAP_GETMODE) {
        const uint32_t mode = capability_mode(p);
        return copy_to(*p.space, a, &mode, sizeof(mode)) ? 0 : -TU_EFAULT;
    }
    if (operation == TU_DEVICE_RIGHTS_GET) {
        uint64_t rights;
        {
            LockedIrq guard(p.authority_lock);
            rights = p.capabilities;
        }
        return copy_to(*p.space, a, &rights, sizeof(rights)) ? 0 : -TU_EFAULT;
    }
    if (operation == TU_DEVICE_RIGHTS_LIMIT) {
        if (a & ~(1ull << TU_DEVICE_PIT))
            return -TU_EINVAL;
        LockedIrq guard(p.authority_lock);
        if (a & ~p.capabilities)
            return -TU_EPERM;
        p.capabilities = a;
        return 0;
    }
    if (operation == TU_GETGROUPS || operation == TU_SETGROUPS) {
        if (a > INT32_MAX)
            return -TU_EINVAL;
        if (operation == TU_GETGROUPS) {
            const auto value = credentials(p);
            if (!a || !value.group_count)
                return value.group_count;
            if (a < value.group_count)
                return -TU_EINVAL;
            return copy_to(*p.space, b, value.groups, value.group_count * sizeof(uint32_t))
                       ? long(value.group_count)
                       : -TU_EFAULT;
        }
        if (a > security::max_groups)
            return -TU_EINVAL;
        if (credentials(p).user.effective != 0)
            return -TU_EPERM;
        uint32_t groups[security::max_groups]{};
        if (a && !copy_from(*p.space, groups, b, a * sizeof(uint32_t)))
            return -TU_EFAULT;
        for (unsigned i = 0; i < a; ++i)
            if (groups[i] == UINT32_MAX)
                return -TU_EINVAL;
        LockedIrq guard(p.authority_lock);
        // A sibling may have dropped privilege while the user buffer faulted.
        if (p.credentials.user.effective != 0)
            return -TU_EPERM;
        p.credentials.group_count = unsigned(a);
        for (unsigned i = 0; i < security::max_groups; ++i)
            p.credentials.groups[i] = groups[i];
        return 0;
    }
    if (operation == TU_GETUID || operation == TU_GETEUID || operation == TU_GETGID ||
        operation == TU_GETEGID || operation == TU_GETRESUID || operation == TU_GETRESGID) {
        const auto value = credentials(p);
        if (operation == TU_GETUID)
            return value.user.real;
        if (operation == TU_GETEUID)
            return value.user.effective;
        if (operation == TU_GETGID)
            return value.group.real;
        if (operation == TU_GETEGID)
            return value.group.effective;
        const auto ids = operation == TU_GETRESUID ? value.user : value.group;
        return copy_to(*p.space, a, &ids.real, sizeof(ids.real)) &&
                       copy_to(*p.space, b, &ids.effective, sizeof(ids.effective)) &&
                       copy_to(*p.space, c, &ids.saved, sizeof(ids.saved))
                   ? 0
                   : -TU_EFAULT;
    }
    // Syscall ID arguments are 32-bit; -1 is reserved for unchanged in setres*.
    const uint32_t real = uint32_t(a), effective = uint32_t(b), saved = uint32_t(c);
    LockedIrq guard(p.authority_lock);
    const bool privileged = p.credentials.user.effective == 0;
    auto& ids = (operation == TU_SETUID || operation == TU_SETRESUID) ? p.credentials.user
                                                                      : p.credentials.group;
    if (operation == TU_SETUID || operation == TU_SETGID) {
        if (real == UINT32_MAX)
            return -TU_EINVAL;
        if (privileged)
            ids = {real, real, real};
        else if (real == ids.real || real == ids.saved)
            ids.effective = real;
        else
            return -TU_EPERM;
        return 0;
    }
    if (operation != TU_SETRESUID && operation != TU_SETRESGID)
        return -TU_ENOSYS;
    if (!privileged && ((real != UINT32_MAX && !ids.contains(real)) ||
                        (effective != UINT32_MAX && !ids.contains(effective)) ||
                        (saved != UINT32_MAX && !ids.contains(saved))))
        return -TU_EPERM;
    if (real != UINT32_MAX)
        ids.real = real;
    if (effective != UINT32_MAX)
        ids.effective = effective;
    if (saved != UINT32_MAX)
        ids.saved = saved;
    return 0;
}
}
