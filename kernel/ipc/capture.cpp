// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A private descriptor authorizes release of pixels by the physical compositor.
// The compositor already owns its scene. No framebuffer or GPU authority is
// exposed to a recorder and the kernel never participates in the pixel copy.
#include <kernel/heap.hpp>
#include <kernel/ipc.hpp>
#include <kernel/local_socket.hpp>
#include <kernel/usb/seat.hpp>
#include <tunix/capture.h>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
namespace {
struct Grant {
    tunix_capture_source source;
    uint64_t seat, owner, image, login;
    uint64_t requester, requester_image;
    bool consumed = false;
};

constexpr size_t charge = sizeof(Grant) + sizeof(vfs::File);

void release(vfs::File& file) {
    memory::deallocate(file.context);
    local_socket_accounting.uncharge(charge);
}

const vfs::Operations operations{nullptr, nullptr, nullptr, release, nullptr, nullptr,
                                 nullptr, false,   false,   nullptr, true};

// Hold no PID or task pins between frames. The accepted socket has an
// immutable connecting image, including if the client later forks or execs.
bool current(const Grant& grant) {
    auto* process = user::lookup(grant.source.pid);
    if (!process)
        return false;
    bool valid;
    {
        LockedIrq guard(process->authority_lock);
        valid = process->incarnation == grant.requester &&
                __atomic_load_n(&process->image_epoch, __ATOMIC_ACQUIRE) == grant.requester_image &&
                !__atomic_load_n(&process->dying, __ATOMIC_ACQUIRE) &&
                process->login.identity == grant.login &&
                process->credentials.user.effective == grant.source.uid &&
                process->credentials.user.real == grant.source.uid;
    }
    user::put(*process);
    return valid;
}

bool same(const tunix_capture_source& a, const tunix_capture_source& b) {
    return a.provider == b.provider && a.output == b.output && a.revision == b.revision &&
           a.width == b.width && a.height == b.height && a.transform == b.transform &&
           a.pid == b.pid && a.uid == b.uid && a.flags == b.flags;
}

long issue(user::Process& caller, int socket, Grant& grant) {
    tunix_login_peer peer{};
    if (auto error = local_socket::stream_peer(socket, peer, grant.requester_image))
        return error;
    grant.requester = peer.process;
    if (peer.login.identity != grant.login || peer.pid != grant.source.pid ||
        peer.uid != grant.source.uid || peer.real_uid != peer.uid || peer.login.uid != peer.uid ||
        !current(grant))
        return -TU_EPERM;
    if (!local_socket_accounting.charge(charge))
        return -TU_ENFILE;
    auto* data = memory::allocate(sizeof(Grant), alignof(Grant));
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage || !data) {
        memory::deallocate(storage);
        memory::deallocate(data);
        local_socket_accounting.uncharge(charge);
        return -TU_ENOMEM;
    }
    auto* file = new (storage) vfs::File{};
    file->operations = &operations;
    file->context = new (data) Grant(grant);
    const auto result = vfs::install_reference(*caller.files, *file, true, TU_RIGHT_STAT);
    vfs::put(file);
    return result;
}
}

long capture_control(user::Process& caller, int descriptor, uintptr_t request, bool deliver) {
    Grant expected{};
    expected.seat = usb::seat::active_login_epoch(caller);
    if (!expected.seat)
        return -TU_EPERM;
    expected.owner = caller.incarnation;
    expected.image = caller.image_epoch;
    {
        LockedIrq guard(caller.authority_lock);
        expected.login = caller.login.identity;
    }
    auto& src = expected.source;
    if (!user::copy_from(*caller.space, &src, request, sizeof(src)))
        return -TU_EFAULT;
    if (!expected.login || !src.provider || !src.output || !src.revision || !src.width ||
        !src.height || src.pid <= 0 || (src.flags & ~TU_CAPTURE_STREAM))
        return -TU_EINVAL;
    if (!deliver)
        return issue(caller, descriptor, expected);

    vfs::File* file;
    if (auto error = vfs::get(*caller.files, descriptor, TU_RIGHT_STAT, file))
        return error;
    long result = -TU_ESTALE;
    if (file->operations == &operations) {
        auto& grant = *static_cast<Grant*>(file->context);
        if (grant.owner == expected.owner && grant.image == expected.image &&
            grant.login == expected.login && grant.seat == expected.seat &&
            same(grant.source, src) && current(grant) &&
            grant.seat == usb::seat::active_login_epoch(caller) &&
            ((src.flags & TU_CAPTURE_STREAM) ||
             !__atomic_exchange_n(&grant.consumed, true, __ATOMIC_ACQ_REL)))
            result = 0;
    }
    vfs::put(file);
    return result;
}
}
