// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/terminal.hpp>
#include <kernel/usb/seat.hpp>
#include <kernel/terminal_service.hpp>
#include <new>

namespace kernel::user {
namespace {
struct StoredGroups : security::GroupBlock {
    task_resource::Ticket charge;
    StoredGroups* next = nullptr;
};

StoredGroups* retiring_groups;
thread::WaitQueue group_events;
thread::Mutex group_reaper_gate;
bool group_reaper_started;

void reap_groups(void*) {
    for (;;) {
        group_events.wait(
            [](void*) { return __atomic_load_n(&retiring_groups, __ATOMIC_ACQUIRE) != nullptr; },
            nullptr);
        auto* list = __atomic_exchange_n(&retiring_groups, nullptr, __ATOMIC_ACQUIRE);
        while (auto* block = list) {
            list = block->next;
            auto charge = static_cast<task_resource::Ticket&&>(block->charge);
            block->~StoredGroups();
            if (!memory::deallocate(block))
                debug::panic("credentials", "could not retire group backing");
        }
    }
}

bool start_group_reaper() {
    if (!group_reaper_gate.lock())
        return false;
    if (!group_reaper_started)
        group_reaper_started = thread::create(reap_groups, nullptr) != nullptr;
    const bool started = group_reaper_started;
    group_reaper_gate.unlock();
    return started;
}

void retire_group_block(security::GroupBlock& storage) {
    auto& block = static_cast<StoredGroups&>(storage);
    auto* head = __atomic_load_n(&retiring_groups, __ATOMIC_RELAXED);
    do {
        block.next = head;
    } while (!__atomic_compare_exchange_n(&retiring_groups, &head, &block, false, __ATOMIC_RELEASE,
                                          __ATOMIC_RELAXED));
    group_events.wake_one();
}

// Heap sort needs no scratch and keeps worst-case work bounded for caller data.
void sort_groups(uint32_t* ids, size_t count) {
    const auto sift = [ids](size_t root, size_t length) {
        while (root < length / 2) {
            auto child = root * 2 + 1;
            if (child + 1 < length && ids[child + 1] > ids[child])
                ++child;
            if (ids[root] >= ids[child])
                break;
            const auto value = ids[root];
            ids[root] = ids[child];
            ids[child] = value;
            root = child;
        }
    };
    for (size_t i = count / 2; i;)
        sift(--i, count);
    while (count > 1) {
        const auto value = ids[--count];
        ids[count] = ids[0];
        ids[0] = value;
        sift(0, count);
    }
}

}

long prepare_supplementary_groups(Process& process, size_t count, uintptr_t input,
                                  security::Credentials& out) {
    if (count > security::max_groups)
        return -TU_EINVAL;
    auto* ids = out.groups;
    const size_t bytes = count * sizeof(*ids);
    if (count > security::inline_groups) {
        const size_t total = sizeof(StoredGroups) + bytes;
        task_resource::Ticket charge;
        if (task_resource::reserve(charge, task_resource::Kind::metadata,
                                   task_resource::Origin::user,
                                   total) != task_resource::Error::none ||
            !start_group_reaper())
            return -TU_ENOMEM;
        auto* storage = memory::allocate(total, alignof(StoredGroups));
        if (!storage)
            return -TU_ENOMEM;
        auto* block = new (storage) StoredGroups{};
        block->charge = static_cast<task_resource::Ticket&&>(charge);
        ids = reinterpret_cast<uint32_t*>(block + 1);
        block->ids = ids;
        block->retire = retire_group_block;
        out.adopt_groups(*block, unsigned(count));
    } else {
        out.group_count = unsigned(count);
    }
    if (count && !copy_from(*process.space, ids, input, bytes))
        return -TU_EFAULT;
    for (size_t i = 0; i < count; ++i)
        if (ids[i] == UINT32_MAX)
            return -TU_EINVAL;
    sort_groups(ids, count);
    return 0;
}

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

// The image gate stabilizes credentials and exec. Shell job control and VT
// selection have separate owners and must be sampled at each admission step.
bool seat_login_generation(Process& p, SeatEpoch& generation) {
    tunix_login_identity login;
    {
        LockedIrq guard(p.authority_lock);
        if (!p.login.identity || p.capability_mode || p.credentials.user.real != p.login.uid ||
            p.credentials.user.effective != p.login.uid)
            return false;
        login = p.login;
    }
    unsigned vt;
    return physical_login_foreground(p, login, vt, generation.foreground) &&
           terminal::service::selected(vt, generation.selection);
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
        if (query.version != TUNIX_LOGIN_VERSION || query.size != sizeof(query) || query.pid <= 0 ||
            query.reserved || !query.process)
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

        ~Unlock() {
            process.image_lock.unlock();
        }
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
    if (!process.workload_gate.lock())
        return -TU_EINTR;

    struct WorkloadGate {
        thread::Mutex& lock;

        ~WorkloadGate() {
            lock.unlock();
        }
    } workload_gate{process.workload_gate};

    account::Usage used;
    if (!process::usage_times(*process.kernel_owner, used))
        return -TU_EAGAIN;
    auto* group = workload::login(value.uid);
    if (!group)
        return -TU_ENOMEM;

    struct WorkloadPin {
        Workload* group;

        ~WorkloadPin() {
            workload::put(group);
        }
    } prepared{group};

    terminal::Transition transition(false);
    const auto error = login_terminal_snapshot(process, value, true);
    if (error)
        return error;
    value.identity = process.incarnation;
    {
        LockedIrq guard(process.authority_lock);
        process.login = value;
    }
    if (!process.controller)
        workload::put(workload::replace_workload(process, *group, used));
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
            if (held) {
                usb::seat::revalidate_login(p.pid);
                p.image_lock.unlock();
            }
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
            return copy_to(*p.space, b, value.group_data(), value.group_count * sizeof(uint32_t))
                       ? long(value.group_count)
                       : -TU_EFAULT;
        }
        if (a > security::max_groups)
            return -TU_EINVAL;
        if (credentials(p).user.effective != 0)
            return -TU_EPERM;
        security::Credentials prepared;
        if (const auto error = prepare_supplementary_groups(p, a, b, prepared))
            return error;
        LockedIrq guard(p.authority_lock);
        // A sibling may have dropped privilege while the user buffer faulted.
        if (p.credentials.user.effective != 0)
            return -TU_EPERM;
        p.credentials.swap_groups(prepared);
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
