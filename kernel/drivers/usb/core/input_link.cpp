// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/input_link.hpp>
#include <kernel/usb/runtime.hpp>
#include <kernel/terminal_service.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/debug.hpp>
#include <tunix/input_ring.h>
#include "../../../proc/user_internal.hpp"

namespace kernel::usb::input_link {
namespace {
struct Peer {
    user::Process* process = nullptr;
    user::Space* space = nullptr;
    uintptr_t address[3]{};
    bool prepared[3]{}, exposed = false;
};

constinit thread::Mutex mutex;
constinit Peer peers[2];
uint64_t physical = 0, identity = 0;

void close() {
    if (physical) {
        auto* control = reinterpret_cast<tunix_input_ring_control*>(memory::direct_base + physical);
        __atomic_store_n(&control->open, 0u, __ATOMIC_RELEASE);
    }
    // Prepared inert pages make closure allocation-free. Both sides may retain
    // cached pointers, but can never access a later incarnation's live backing.
    for (auto& peer : peers) {
        if (!peer.space)
            continue;
        for (unsigned i = 0; i < 3; ++i) {
            if (!peer.address[i])
                continue;
            const bool closed =
                peer.exposed && peer.prepared[i]
                    ? user::close_service_mapping(*peer.space, peer.address[i], &peer)
                    : user::revoke_service_mapping(*peer.space, peer.address[i], &peer);
            if (!closed)
                debug::panic("input-link", "lost private mapping");
        }
        user::release_space(*peer.space);
        peer = {};
    }
    if (physical)
        memory::pages.release(physical, 3);
    physical = 0;
    runtime::notify_change();
    terminal::service::kick_direct_for(0);
}
}

bool online() {
    if (!mutex.lock())
        return false;
    const bool result = peers[0].process && peers[1].process && physical;
    mutex.unlock();
    return result;
}

void retire(user::Process& process) {
    if (!mutex.lock())
        debug::panic("input-link", "retirement outside thread context");
    for (const auto& peer : peers)
        if (peer.process == &process) {
            close();
            break;
        }
    mutex.unlock();
}

long enroll(user::Process& process, uintptr_t output) {
    const auto role = user::active_service_role(process);
    if (role != service_image::Role::input && role != service_image::Role::terminal)
        return -TU_EPERM;
    if (!mutex.lock())
        return -TU_EINTR;

    struct Unlock {
        ~Unlock() {
            mutex.unlock();
        }
    } unlock;

    auto& peer = peers[role == service_image::Role::input ? 0 : 1];
    if (peer.process)
        return -TU_EBUSY;
    if (__atomic_load_n(&process.space->process_owners, __ATOMIC_ACQUIRE) != 1)
        return -TU_EBUSY;
    if (!physical) {
        if (identity == UINT64_MAX)
            return -TU_EOVERFLOW;
        physical = memory::pages.allocate(3);
        if (!physical)
            return -TU_ENOMEM;
        auto* bytes = reinterpret_cast<uint8_t*>(memory::direct_base + physical);
        for (unsigned i = 0; i < 12288; ++i)
            bytes[i] = 0;
        auto* control = reinterpret_cast<tunix_input_ring_control*>(bytes);
        control->identity = ++identity;
        control->version = 1;
    }
    peer.process = &process;
    peer.space = process.space;
    user::retain_space(*peer.space);
    for (unsigned i = 0; i < 3; ++i) {
        peer.address[i] =
            user::reserve_service_mapping(*peer.space, physical + i * 4096, 4096, &peer);
        if (!peer.address[i]) {
            close();
            return -TU_ENOMEM;
        }
        peer.prepared[i] = user::prepare_service_mapping_close(*peer.space, peer.address[i], &peer);
        const bool writable = i == (role == service_image::Role::input ? 1u : 2u);
        if (!peer.prepared[i] ||
            !user::activate_service_mapping(*peer.space, peer.address[i], &peer,
                                            user::read | (writable ? unsigned(user::write) : 0))) {
            close();
            return -TU_ENOMEM;
        }
    }
    const tunix_input_ring_attachment attachment{peer.address[0], peer.address[1], peer.address[2]};
    peer.exposed = true;
    if (!user::copy_to(*peer.space, output, &attachment, sizeof(attachment))) {
        close();
        return -TU_EFAULT;
    }
    if (peers[0].process && peers[1].process) {
        auto* control = reinterpret_cast<tunix_input_ring_control*>(memory::direct_base + physical);
        __atomic_store_n(&control->open, 1u, __ATOMIC_RELEASE);
        runtime::notify_change();
        terminal::service::kick_direct_for(0);
    }
    return 0;
}
}
