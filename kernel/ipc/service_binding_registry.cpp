// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "render_queues.hpp"
#include "unix_lanes.hpp"
#include <kernel/local_socket.hpp>
#include <kernel/display_surface.hpp>
#include <kernel/ipc.hpp>
#include <kernel/service_bindings.hpp>
#include <kernel/terminal_direct.hpp>
#include <kernel/stream_service.hpp>
#include <kernel/network_socket.hpp>
#include <kernel/debug.hpp>
#include "../proc/user_internal.hpp"

namespace kernel::service_binding {
namespace {
// Fixed policy set; a new service adapter must explicitly participate in every
// process/FD lifetime transition instead of adding new hooks throughout VFS.
constinit Pool* const pools[]{&terminal::direct::bindings, &stream_service::bindings,
                              &network_socket::bindings};
}

long notify(unsigned operation, uint64_t protocol, uint64_t identity) {
    if (protocol == TU_INTERFACE_RENDER_QUEUE && operation == TU_BINDING_KICK)
        return ipc::render_queues::kick(*user::current_task()->process, identity);
    if (protocol != TU_INTERFACE_UNIX ||
        (operation != TU_BINDING_WAIT && operation != TU_BINDING_KICK &&
         operation != TU_BINDING_POLL_READ))
        return -TU_EINVAL;
    const tunix_service_binding request{
        1, sizeof(request), TU_INTERFACE_UNIX, 0, -1, 0, identity, 0, 0, 0};
    return ipc::direct::control(*user::current_task()->process, operation, request, 0);
}

long control(unsigned operation, uintptr_t address) {
    auto& process = *user::current_task()->process;
    tunix_service_binding request{};
    if (!user::copy_from(*process.space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    if (operation > TU_BINDING_TRANSMIT_WINDOW || request.version != 1 ||
        request.bytes != sizeof(request) || request.flags || request.reserved ||
        request.reserved2 || request.control)
        return -TU_EINVAL;
    if (request.interface == TU_INTERFACE_FD) {
        if (operation != TU_BINDING_ENROLL || request.descriptor < 0 || request.identity ||
            request.sequence)
            return -TU_EINVAL;
        // This probe only selects a protocol. A concurrent replacement may
        // change the answer. Enrollment always pins the current description
        // again under its gate and performs the original admission checks.
        vfs::File* file = nullptr;
        if (auto error = vfs::get(*process.files, unsigned(request.descriptor), 0, file))
            return error;
        if (local_socket::matches(*file) || ipc::direct::anonymous(*file))
            request.interface = TU_INTERFACE_UNIX;
        else
            for (auto* pool : pools)
                if (pool->matches(*file)) {
                    request.interface = pool->interface();
                    break;
                }
        vfs::put(file);
    }
    if (request.interface == TU_INTERFACE_RENDER_QUEUE)
        return ipc::render_queues::control(process, operation, request, address);
    if (request.interface == TU_INTERFACE_UNIX)
        return ipc::direct::control(process, operation, request, address);
    Pool* selected = nullptr;
    for (auto* pool : pools)
        if (pool->interface() == request.interface)
            selected = pool;
    if (!selected)
        return -TU_ENOTSUP;
    if (operation == TU_BINDING_ENROLL) {
        if (request.descriptor < 0 || request.identity || request.sequence)
            return -TU_EINVAL;
        const auto publish = [](user::Process& process, uintptr_t output, uint32_t interface,
                                unsigned descriptor, uint64_t identity, uintptr_t control) -> long {
            const tunix_service_binding result{1,
                                               sizeof(tunix_service_binding),
                                               interface,
                                               0,
                                               int32_t(descriptor),
                                               0,
                                               identity,
                                               control,
                                               0,
                                               0};
            return user::copy_to(*process.space, output, &result, sizeof(result)) ? 0 : -TU_EFAULT;
        };
        return selected->enroll(process, unsigned(request.descriptor), address, publish);
    }
    if (request.descriptor != -1 || !request.identity ||
        (operation != TU_BINDING_WAIT && operation < TU_BINDING_RECEIVE_WINDOW && request.sequence))
        return -TU_EINVAL;
    if (operation >= TU_BINDING_RECEIVE_WINDOW)
        return selected->window(process, request.identity, request.sequence,
                                operation == TU_BINDING_TRANSMIT_WINDOW);
    if (operation == TU_BINDING_RELEASE)
        return selected->release(process, request.identity);
    return selected->wait(process, request.identity, request.sequence,
                          operation == TU_BINDING_KICK);
}

void retire_process(user::Process& process) {
    device::display_surface::retire_process(process);
    ipc::nic_queues_retire(process);
    ipc::render_queues::retire(process);
    ipc::direct::retire(process);
    for (auto* pool : pools)
        pool->retire_process(process);
}

FilesChange::FilesChange(vfs::Files& files) : files_(files) {
    if (!files_.enrollment_gate.lock())
        debug::panic("service-binding", "descriptor mutation outside thread context");
}

void FilesChange::retire(unsigned descriptor) {
    if (descriptor >= vfs::max_descriptors)
        return;
    ipc::render_queues::retire(files_, int(descriptor));
    ipc::direct::retire(files_, int(descriptor));
    for (auto* pool : pools)
        pool->retire_files(files_, int(descriptor));
}

void FilesChange::retire_all() {
    ipc::render_queues::retire(files_, -1);
    ipc::direct::retire(files_, -1);
    for (auto* pool : pools)
        pool->retire_files(files_, -1);
}

void FilesChange::release() {
    if (held_) {
        held_ = false;
        files_.enrollment_gate.unlock();
    }
}

FilesChange::~FilesChange() {
    release();
}

DescriptionChange::DescriptionChange(vfs::File& file) {
    if (local_socket::matches(file) || ipc::direct::anonymous(file)) {
        local_ = &file;
        return;
    }
    for (auto* pool : pools) {
        if (!pool->matches(file))
            continue;
        // One immutable backend identity per file description. Future registry
        // additions must keep matches disjoint; names/FD numbers never select it.
        pool_ = pool;
        pool_->lock();
        mirrors_ = pool_->flag_mirrors(file);
        if (!mirrors_)
            pool_->withdraw_description(file);
        break;
    }
}

void DescriptionChange::published(unsigned flags) {
    if (local_)
        ipc::direct::publish_flags(*local_);
    for (auto* m = mirrors_ ? *mirrors_ : nullptr; m; m = m->next)
        __atomic_store_n(m->flags, flags, __ATOMIC_RELEASE);
}

DescriptionChange::~DescriptionChange() {
    if (pool_)
        pool_->unlock();
}
}
