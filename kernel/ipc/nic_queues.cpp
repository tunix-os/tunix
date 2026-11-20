#include <kernel/ipc.hpp>
#include <kernel/debug.hpp>
#include <kernel/nic_queue_layout.hpp>
#include <kernel/shared_limits.hpp>
#include <tunix/nic_queue.h>
#include "../proc/user_internal.hpp"

namespace kernel::ipc {
namespace {
// A table entry owns backing references, not processes or file tables. Mappings
// independently pin their objects: peer death never frees bytes under a reader.
struct Owner {
    uint64_t incarnation{}, image{};

    bool matches(const user::Process& p) const {
        return incarnation == p.incarnation &&
               image == __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE);
    }
};

struct Bundle {
    uint64_t identity{};
    Owner network{}, driver{};
    uint32_t entries{}, direction{};
    bool attached{}, network_closed{}, driver_closed{};
    user::SharedObject* objects[2]{};
};

thread::Mutex gate;
// Two simultaneously retained network instances, each with two 16-group
// devices and a TX/RX lane per group. Backing bytes have independent VM quotas.
Bundle bundles[128]{};
uint64_t next_identity = 1;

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

void clear(Bundle& b) {
    for (auto* object : b.objects)
        if (object)
            user::release_shared(*object);
    b = {};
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
                                              *b.objects[nic_layout::object(i)], nic_layout::offset(b.entries, i), permissions);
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
    Guard lock;
    for (auto& b : bundles) {
        if (!b.identity)
            continue;
        if (b.network.matches(process))
            b.network_closed = true;
        if (b.driver.matches(process))
            b.driver_closed = true;
        if ((b.network_closed && (!b.attached || b.driver_closed)) ||
            (b.driver_closed && !b.attached))
            clear(b);
    }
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
            (request.direction != 1 && request.direction != 2) || request.entries < TU_NIC_QUEUE_MIN_ENTRIES ||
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
        user::put(*provider);
        Guard lock;
        Bundle* free = nullptr;
        unsigned owned = 0;
        for (auto& b : bundles) {
            if (!b.identity)
                free = &b;
            else if (b.network.matches(process))
                ++owned;
        }
        if (!free || owned >= 64 || next_identity == UINT64_MAX)
            return -TU_ENOSPC;
        auto& b = *free;
        b.identity = next_identity++;
        b.network = {process.incarnation, process.image_epoch};
        b.driver = driver;
        b.entries = request.entries;
        b.direction = request.direction;
        for (unsigned i = 0; i < 2; ++i) {
            b.objects[i] = user::create_shared(nic_layout::bytes(b.entries),
                user::credentials(process).user.real, error, user::shared_limits::network_objects);
            if (!b.objects[i]) {
                clear(b);
                return error;
            }
        }
        error = publish(b, process, false, output, request.descriptor);
        if (error)
            clear(b);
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
    Guard lock;
    for (auto& b : bundles) {
        if (!request.identity || b.identity != request.identity)
            continue;
        const bool driver = b.driver.matches(process);
        if (!driver && !b.network.matches(process))
            return -TU_EPERM;
        if (operation == TU_NIC_QUEUE_RELEASE) {
            if (driver)
                b.driver_closed = true;
            else
                b.network_closed = true;
            if (b.network_closed && (!b.attached || b.driver_closed))
                clear(b);
            return 0;
        }
        if (!driver || peer.role != TU_ROLE_NETWORK || peer.flags != TUNIX_SERVICE_PEER_DELEGATED ||
            peer.incarnation != b.network.incarnation || peer.image != b.network.image ||
            peer.provider != b.driver.incarnation)
            return -TU_EPERM;
        if (b.attached || b.network_closed || b.driver_closed)
            return -TU_EBUSY;
        const auto error = publish(b, process, true, output, request.descriptor);
        if (!error)
            b.attached = true;
        return error;
    }
    return -TU_ENOENT;
}
}
