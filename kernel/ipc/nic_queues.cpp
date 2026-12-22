// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ipc.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <kernel/nic_queue_layout.hpp>
#include <tunix/nic_queue.h>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
namespace {
// A bundle owns backing references. Mappings independently pin their objects,
// so peer death never frees pages under a surviving reader.
struct Owner {
    uint64_t incarnation{}, image{};

    bool matches(const user::Process& p) const {
        return incarnation == p.incarnation &&
               image == __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE);
    }
};

struct Bundle {
    ObjectNode identity_node, network_node, driver_node;
    Bundle* retired_next = nullptr;
    uint64_t identity{};
    Owner network{}, driver{};
    uint32_t entries{}, direction{};
    bool attached{}, network_closed{}, driver_closed{};
    user::SharedObject* objects[2]{};
};

thread::Mutex gate;
ObjectIndex bundles, network_bundles, driver_bundles;
uint64_t next_identity = 1;

unsigned __int128 owner_key(uint64_t incarnation, uint64_t bundle = 0) {
    return (static_cast<unsigned __int128>(incarnation) << 64) | bundle;
}

struct Guard {
    Guard() {
        if (!gate.lock())
            debug::panic("nic-queues", "enrollment outside sleepable thread context");
    }

    ~Guard() {
        gate.unlock();
    }
};

size_t extent(const Bundle& b, unsigned i) {
    return nic_layout::extent(b.entries, i);
}

void destroy(Bundle* b) {
    while (b) {
        auto* next = b->retired_next;
        for (auto* object : b->objects)
            if (object)
                user::release_shared(*object);
        memory::deallocate(b);
        b = next;
    }
}

// Each open side is indexed separately. The final side to close withdraws the
// ID, while detached mapping aliases keep their own backing references.
void close_side(Bundle& b, bool driver, Bundle*& retired) {
    auto& closed = driver ? b.driver_closed : b.network_closed;
    if (closed)
        return;
    closed = true;
    auto& index = driver ? driver_bundles : network_bundles;
    auto& node = driver ? b.driver_node : b.network_node;
    if (!index.remove(node))
        debug::panic("nic-queues", "missing peer membership");
    if (b.attached && !(b.network_closed && b.driver_closed))
        return;
    if ((!b.network_closed && !network_bundles.remove(b.network_node)) ||
        (!b.driver_closed && !driver_bundles.remove(b.driver_node)) ||
        !bundles.remove(b.identity_node))
        debug::panic("nic-queues", "missing retiring bundle");
    b.retired_next = retired;
    retired = &b;
}

void retire_side(user::Process& process, bool driver, Bundle*& retired) {
    auto& index = driver ? driver_bundles : network_bundles;
    auto cursor = owner_key(process.incarnation);
    while (auto* node = index.lower_bound(cursor)) {
        if (node->key >> 64 != process.incarnation)
            break;
        cursor = node->key + 1;
        auto& b = *static_cast<Bundle*>(node->object);
        if ((driver ? b.driver : b.network).matches(process))
            close_side(b, driver, retired);
    }
}

void register_bundle(Bundle& b) {
    if (!bundles.insert(b.identity_node, b.identity, &b) ||
        !network_bundles.insert(b.network_node, owner_key(b.network.incarnation, b.identity), &b) ||
        !driver_bundles.insert(b.driver_node, owner_key(b.driver.incarnation, b.identity), &b))
        debug::panic("nic-queues", "duplicate bundle identity");
}

long publish(Bundle& b, user::Process& process, bool driver, uintptr_t output, int fd) {
    tunix_nic_queue result{};
    result.version = TUNIX_NIC_QUEUE_VERSION;
    result.size = sizeof(result);
    result.descriptor = fd;
    result.entries = b.entries;
    result.direction = b.direction;
    result.identity = b.identity;
    result.driver = b.driver.incarnation;
    long error = 0;
    for (unsigned i = 0; i < 6; ++i) {
        // Network owns SQ records/producer and CQ consumer. Driver owns the rest.
        const bool network_writes = nic_layout::network_writes(i);
        const unsigned permissions =
            user::read | ((network_writes != driver) ? unsigned(user::write) : 0u);
        const auto address = user::map_shared(*process.space, 0, extent(b, i), permissions,
                                              *b.objects[nic_layout::object(i)],
                                              nic_layout::offset(b.entries, i), permissions);
        if (address < 0) {
            error = address;
            break;
        }
        result.mapping[i] = uintptr_t(address);
    }
    if (!error && !user::copy_to(*process.space, output, &result, sizeof(result)))
        error = -TU_EFAULT;
    if (error)
        for (unsigned i = 0; i < 6; ++i)
            if (result.mapping[i])
                user::unmap_shared_if(*process.space, result.mapping[i], extent(b, i),
                                      user::shared_identity(*b.objects[nic_layout::object(i)]));
    return error;
}
}

void nic_queues_retire(user::Process& process) {
    Bundle* retired = nullptr;
    {
        Guard lock;
        retire_side(process, false, retired);
        retire_side(process, true, retired);
    }
    destroy(retired);
}

long nic_queue_control(unsigned operation, uintptr_t output) {
    auto& process = *user::current_task()->process;
    tunix_nic_queue request{};
    if (!user::copy_from(*process.space, &request, output, sizeof(request)))
        return -TU_EFAULT;
    if (request.version != TUNIX_NIC_QUEUE_VERSION || request.size != sizeof(request) ||
        request.reserved)
        return -TU_EINVAL;
    const auto role = user::active_service_role(process);
    if (role != service_image::Role::network && role != service_image::Role::nic_driver)
        return -TU_EPERM;
    if (operation == TU_NIC_QUEUE_ATTACH || operation == TU_NIC_BUFFER_MAP) {
        if (request.entries || request.driver ||
            (request.direction && operation == TU_NIC_QUEUE_ATTACH))
            return -TU_EINVAL;
        for (auto address : request.mapping)
            if (address)
                return -TU_EINVAL;
        if (operation == TU_NIC_BUFFER_MAP && request.identity)
            return -TU_EINVAL;
    }
    if (operation == TU_NIC_BUFFER_MAP) {
        if (role != service_image::Role::nic_driver ||
            (request.direction != 1 && request.direction != 2))
            return -TU_EPERM;
        const auto error = nic_buffer_map(request.descriptor, request.direction == 2,
                                          request.mapping[0], request.identity, request.entries);
        if (error)
            return error;
        if (!user::copy_to(*process.space, output, &request, sizeof(request))) {
            user::unmap_shared_if(*process.space, request.mapping[0], request.entries,
                                  request.identity);
            return -TU_EFAULT;
        }
        return 0;
    }
    if (operation == TU_NIC_QUEUE_CREATE) {
        if (role != service_image::Role::network || request.identity || request.driver ||
            (request.direction != 1 && request.direction != 2) ||
            request.entries < TU_NIC_QUEUE_MIN_ENTRIES ||
            request.entries > TU_NIC_QUEUE_MAX_ENTRIES || (request.entries & (request.entries - 1)))
            return -TU_EINVAL;
        for (auto address : request.mapping)
            if (address)
                return -TU_EINVAL;
        user::Process* provider = nullptr;
        auto error = service_provider(request.descriptor, uint32_t(service_image::Role::nic_driver),
                                      provider);
        if (error)
            return error;
        const Owner driver{provider->incarnation,
                           __atomic_load_n(&provider->image_epoch, __ATOMIC_ACQUIRE)};
        const Owner network{process.incarnation,
                            __atomic_load_n(&process.image_epoch, __ATOMIC_ACQUIRE)};
        auto* storage = memory::allocate(sizeof(Bundle), alignof(Bundle));
        auto* b = storage ? new (storage) Bundle{} : nullptr;
        if (!b) {
            user::put(*provider);
            return -TU_ENOMEM;
        }
        b->network = network;
        b->driver = driver;
        b->entries = request.entries;
        b->direction = request.direction;
        const auto uid = user::credentials(process).user.real;
        for (auto& object : b->objects) {
            object = user::create_shared(nic_layout::bytes(b->entries), uid, error);
            if (!object)
                break;
        }
        if (!error) {
            Guard lock;
            // Allocation can sleep past exec or service revocation. Recheck
            // under the retirement gate before exposing a new identity.
            if (!network.matches(process) || user::active_service_role(process) != role)
                error = -TU_EPERM;
            else if (!driver.matches(*provider) ||
                     user::active_service_role(*provider) != service_image::Role::nic_driver)
                error = -TU_ECONNREFUSED;
            else if (next_identity == UINT64_MAX)
                error = -TU_EOVERFLOW;
            else {
                b->identity = next_identity++;
                error = publish(*b, process, false, output, request.descriptor);
                if (!error)
                    register_bundle(*b);
            }
        }
        user::put(*provider);
        if (error)
            destroy(b);
        return error;
    }
    tunix_service_peer peer{};
    if (operation == TU_NIC_QUEUE_ATTACH) {
        if (role != service_image::Role::nic_driver)
            return -TU_EPERM;
        const auto error = service_peer(request.descriptor, peer);
        if (error)
            return error;
    } else if (operation != TU_NIC_QUEUE_RELEASE)
        return -TU_EINVAL;
    Bundle* retired = nullptr;
    long error = 0;
    {
        Guard lock;
        auto* node = bundles.find(request.identity);
        if (!node)
            return -TU_ENOENT;
        auto& b = *static_cast<Bundle*>(node->object);
        const bool driver = b.driver.matches(process);
        if (!driver && !b.network.matches(process))
            return -TU_EPERM;
        if (operation == TU_NIC_QUEUE_RELEASE) {
            close_side(b, driver, retired);
        } else {
            if (!driver || peer.role != TU_ROLE_NETWORK ||
                peer.flags != TUNIX_SERVICE_PEER_DELEGATED ||
                peer.incarnation != b.network.incarnation || peer.image != b.network.image ||
                peer.provider != b.driver.incarnation || user::active_service_role(process) != role)
                return -TU_EPERM;
            if (b.attached || b.network_closed || b.driver_closed)
                return -TU_EBUSY;
            error = publish(b, process, true, output, request.descriptor);
            if (!error)
                b.attached = true;
        }
    }
    destroy(retired);
    return error;
}
}
