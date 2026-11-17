#include "user_internal.hpp"
#include <kernel/terminal.hpp>

namespace kernel::user {
security::Credentials credentials(Process& p) {
    LockedIrq guard(p.authority_lock);
    return p.credentials;
}

bool capability_mode(Process& p) {
    LockedIrq guard(p.authority_lock);
    return p.capability_mode;
}

long login_terminal_owner(terminal::Instance& target, const tunix_login_terminal& owner) {
    auto& process = *current_task()->process;
    if (credentials(process).user.effective)
        return -TU_EPERM;
    if (!terminal::physical(target))
        return -TU_ENOTSUP;
    terminal::Transition transition(target, false);
    tunix_login_identity current{};
    if (login_terminal_snapshot(process, current, false) ||
        owner.terminal != target.authority.device_id || owner.terminal != current.terminal ||
        owner.generation != current.generation)
        return -TU_ESTALE;
    LockedIrq guard(target.metadata_lock);
    target.inode_uid = owner.uid;
    target.inode_gid = owner.gid;
    target.inode_mode = owner.mode;
    return 0;
}

void login_peer_snapshot(Process& process, tunix_login_peer& result) {
    result = {};
    result.version = TUNIX_LOGIN_VERSION;
    result.size = sizeof(result);
    result.process = process.incarnation;
    result.pid = process.pid;
    {
        LockedIrq guard(process.authority_lock);
        result.uid = process.credentials.user.effective;
        result.real_uid = process.credentials.user.real;
        result.gid = process.credentials.group.effective;
        result.login = process.login;
    }
    tunix_login_identity terminal{};
    if (!login_terminal_snapshot(process, terminal, false)) {
        result.terminal = terminal.terminal;
        result.generation = terminal.generation;
    }
}

long login_control(uint64_t operation, uintptr_t address) {
    auto& process = *current_task()->process;
    if (operation == TU_LOGIN_INSPECT) {
        {
            LockedIrq guard(process.authority_lock);
            if (process.credentials.user.effective || process.capability_mode)
                return -TU_EPERM;
        }
        tunix_login_query query{};
        if (!copy_from(*process.space, &query, address, sizeof(query)))
            return -TU_EFAULT;
        if (query.version != TUNIX_LOGIN_VERSION || query.size != sizeof(query) ||
            query.pid <= 0 || query.reserved || !query.process)
            return -TU_EINVAL;
        auto* target = lookup(query.pid);
        if (!target)
            return -TU_ESRCH;
        long error = 0;
        if (target->incarnation != query.process) {
            error = -TU_ESTALE;
        } else {
            LockedIrq guard(target->authority_lock);
            query.login = target->login;
        }
        put(*target);
        if (error)
            return error;
        return copy_to(*process.space, address, &query, sizeof(query)) ? 0 : -TU_EFAULT;
    }
    if (operation != TU_LOGIN_GET && operation != TU_LOGIN_SET)
        return -TU_EINVAL;
    tunix_login_identity value{};
    if (!copy_from(*process.space, &value, address, sizeof(value)))
        return -TU_EFAULT;
    if (value.version != TUNIX_LOGIN_VERSION || value.size != sizeof(value) || value.reserved)
        return -TU_EINVAL;
    for (auto byte : value.padding)
        if (byte)
            return -TU_EINVAL;
    if (operation == TU_LOGIN_GET) {
        {
            LockedIrq guard(process.authority_lock);
            value = process.login;
        }
        if (!value.identity)
            return -TU_ENXIO;
        return copy_to(*process.space, address, &value, sizeof(value)) ? 0 : -TU_EFAULT;
    }
    if (value.identity || value.terminal || value.generation || value.uid == UINT32_MAX)
        return -TU_EINVAL;
    unsigned length = 0;
    while (length < sizeof(value.name) && value.name[length]) {
        const char c = value.name[length];
        if (!((c >= 'a' && c <= 'z') || c == '_' ||
              (length && ((c >= '0' && c <= '9') || c == '-'))))
            return -TU_EINVAL;
        ++length;
    }
    if (!length || length == sizeof(value.name))
        return -TU_EINVAL;
    for (unsigned i = length; i < sizeof(value.name); ++i)
        if (value.name[i])
            return -TU_EINVAL;
    if (!vfs::lock(process.image_lock))
        return -TU_EINTR;
    struct Unlock {
        Process& process;
        ~Unlock() { process.image_lock.unlock(); }
    } unlock{process};
    {
        LockedIrq guard(process.authority_lock);
        if (process.credentials.user.effective || process.capability_mode ||
            process.no_new_privileges || process.login.identity)
            return -TU_EPERM;
    }
    if (active_service_role(process) != service_image::Role::none)
        return -TU_EPERM;
    if (__atomic_load_n(&process.task_count, __ATOMIC_ACQUIRE) != 1)
        return -TU_EBUSY;
    terminal::Transition transition(false);
    const auto error = login_terminal_snapshot(process, value, true);
    if (error)
        return error;
    value.identity = process.incarnation;
    {
        LockedIrq guard(process.authority_lock);
        process.login = value;
    }
    return 0; // No usercopy after the one-way identity publication.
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
