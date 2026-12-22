// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/terminal_direct.hpp>
#include <kernel/terminal.hpp>
#include <kernel/pty.hpp>
#include <kernel/terminal_service.hpp>
#include <kernel/service_image.hpp>
#include <tunix/terminal_direct.h>
#include "../proc/user_internal.hpp"

namespace kernel::terminal::direct {
namespace {
long attach(vfs::File& file, uint64_t identity, uint64_t incarnation,
            const uintptr_t (&addresses)[3]) {
    tunix_terminal_message message{};
    message.operation = TU_TERMINAL_ATTACH;
    pty::address(file, message);
    if (!pty::matches(file))
        message.terminal = wire(instance(file));
    message.token = identity;
    const tunix_terminal_attachment mapping{addresses[0], addresses[1], addresses[2]};
    __builtin_memcpy(message.data, &mapping, sizeof(mapping));
    message.size = sizeof(mapping);
    return service::call(message, incarnation);
}

bool detach(vfs::File& file, uint64_t identity, uint64_t incarnation) {
    tunix_terminal_message message{};
    message.operation = TU_TERMINAL_DETACH;
    pty::address(file, message);
    if (!pty::matches(file))
        message.terminal = wire(instance(file));
    message.token = identity;
    return service::call(message, incarnation) == 0;
}

long export_to(user::Process& process, uintptr_t output, uint32_t, unsigned, uint64_t identity,
               uintptr_t control) {
    tunix_terminal_message message{};
    message.id = identity;
    message.token = control;
    return user::copy_to(*process.space, output, &message, sizeof(message)) ? 0 : -TU_EFAULT;
}

const service_binding::Backend backend{
    TU_INTERFACE_TERMINAL,
    lock_authority,
    unlock_authority,
    vfs::terminal_file,
    [](user::Process&, vfs::File& file) {
        return pty::matches(file) ? pty::eligible(file)
                                  : description_live(file) && direct_allowed(instance(file));
    },
    [](vfs::File& file, uint64_t& incarnation) {
        return pty::matches(file) ? pty::pin_owner(file, incarnation)
                                  : service::pin_owner(incarnation);
    },
    attach,
    detach,
    service::activate_direct,
    service::kick_direct,
    nullptr,
    nullptr,
    [](vfs::File& file, uint64_t incarnation, uint32_t* open) {
        return pty::matches(file) ? pty::activate(file, incarnation, open)
                                  : service::activate_direct(incarnation, open);
    },
    [](const vfs::File& file) {
        return pty::matches(file) ? instance(file).authority.device_id : wire(instance(file));
    },
    service::kick_direct_for};
}

constinit service_binding::Pool bindings{backend};

void disconnected() {
    bindings.disconnected();
}

void wake() {
    bindings.wake();
}

void withdraw_all() {
    bindings.withdraw_all();
}

void withdraw_process(user::Process& process) {
    bindings.withdraw_process(process);
}

long control(unsigned operation, uintptr_t buffer) {
    auto* task = user::current_task();
    if (!task)
        return -TU_EPERM;
    tunix_terminal_message message{};
    if (!user::copy_from(*task->process->space, &message, buffer, sizeof(message)))
        return -TU_EFAULT;
    if (operation == TU_TERMINAL_ENROLL)
        return bindings.enroll(*task->process, message.argument, buffer, export_to);
    if (operation == TU_TERMINAL_WAKE) {
        if (user::active_service_role(*task->process) != service_image::Role::terminal)
            return -TU_EPERM;
        bindings.wake();
        return 0;
    }
    if (operation != TU_TERMINAL_WAIT && operation != TU_TERMINAL_KICK)
        return -TU_EINVAL;
    return bindings.wait(*task->process, message.token, message.argument,
                         operation == TU_TERMINAL_KICK);
}
}
