// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include <kernel/service_bindings.hpp>
#include <kernel/debug.hpp>
#include <kernel/clock.hpp>
#include <new>
#include <tunix/network_receive.hpp>
#include "../proc/user_internal.hpp"

namespace kernel::service_binding {
namespace {
struct Guard {
    const Backend& backend;

    explicit Guard(const Backend& value) : backend(value) {
        backend.lock();
    }

    ~Guard() {
        backend.unlock();
    }
};
}

uint32_t* Pool::sequence(const Binding& b) {
    return b.completion;
}

void Pool::drop(Binding& b) {
    if (b.mirror.previous) {
        *b.mirror.previous = b.mirror.next;
        if (b.mirror.next)
            b.mirror.next->previous = b.mirror.previous;
    }
    {
        LockedIrq guard(index_lock_);
        if (b.control)
            __atomic_store_n(&b.control->open, 0u, __ATOMIC_RELEASE);
    }
    // A confirmed detach permits server VA reuse. If the worker did not confirm,
    // replace its aliases with prepared inert backing as well: a delayed/stuck
    // worker must never mistake a new binding at the same VA for its old one.
    const bool detached = !b.attached || backend_.detach(*b.file, b.identity, b.incarnation);
    drop_window(b, b.rx, detached, false);
    drop_window(b, b.tx, detached, true);
    if (!b.group) {
        for (unsigned i = 0; i < 3; ++i) {
            if (b.server_address[i]) {
                const bool retired =
                    detached ? user::revoke_service_mapping(*b.server, b.server_address[i], &b)
                             : user::close_service_mapping(*b.server, b.server_address[i], &b);
                if (!retired)
                    debug::panic("service-binding", "lost service mapping");
            }
            if (b.client_address[i]) {
                const bool retired =
                    b.exposed ? user::close_service_mapping(*b.client, b.client_address[i], &b)
                              : user::revoke_service_mapping(*b.client, b.client_address[i], &b);
                if (!retired)
                    debug::panic("service-binding", "lost prepared client mapping");
            }
        }
    }
    {
        LockedIrq guard(index_lock_);
        if (b.control) {
            if (!identities_.remove(b.identity_node) || !descriptors_.remove(b.descriptor_node) ||
                !by_provider_.remove(b.provider_node))
                debug::panic("service-binding", "lost binding index");
        }
    }
    if (b.group)
        drop_group(b, detached);
    completions_.wake_all();
    if (b.charged)
        __atomic_sub_fetch(&b.files->service_bindings, 1u, __ATOMIC_RELEASE);
    vfs::put(b.file);
    vfs::release(b.files);
    if (b.client)
        user::release_space(*b.client);
    if (b.server)
        user::release_space(*b.server);
    if (b.physical && !b.group)
        memory::pages.release(b.physical, 3);
    b.~Binding();
    ipc::funded::deallocate(&b);
}

struct Enrollment {
    vfs::Files& files;

    explicit Enrollment(vfs::Files& f) : files(f) {
        if (!files.enrollment_gate.lock())
            debug::panic("service-binding", "enrollment outside thread context");
    }

    ~Enrollment() {
        files.enrollment_gate.unlock();
    }
};

Pool::Binding* Pool::find(const Wait& wait) {
    return binding(identities_.find(key(uintptr_t(wait.process), wait.identity)));
}

bool Pool::complete(void* pointer) {
    auto& wait = *static_cast<Wait*>(pointer);
    LockedIrq guard(wait.pool->index_lock_);
    auto* b = wait.pool->find(wait);
    return !b || !__atomic_load_n(&b->control->open, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(sequence(*b), __ATOMIC_ACQUIRE) >= wait.sequence;
}

void Pool::disconnected(uint64_t incarnation) {
    LockedIrq guard(index_lock_);
    auto* node = incarnation ? first_for(by_provider_, incarnation) : by_provider_.lower_bound(0);
    while (node && (!incarnation || uint64_t(node->key >> 64) == incarnation)) {
        __atomic_store_n(&binding(node)->control->open, 0u, __ATOMIC_RELEASE);
        if (node->key == ~Key{0})
            break;
        node = by_provider_.lower_bound(node->key + 1);
    }
}

void Pool::wake() {
    completions_.wake_all();
}

void Pool::withdraw_all() {
    while (auto* b = binding(identities_.lower_bound(0)))
        drop(*b);
}

void Pool::invalidate_matching(bool (*match)(const vfs::File&, const void*), const void* context) {
    {
        LockedIrq guard(index_lock_);
        for (auto* node = identities_.lower_bound(0); node;
             node = identities_.lower_bound(node->key + 1)) {
            const auto* b = binding(node);
            if (match(*b->file, context))
                __atomic_store_n(&b->control->open, 0u, __ATOMIC_RELEASE);
        }
    }
    completions_.wake_all();
}

void Pool::withdraw_matching(bool (*matches)(const vfs::File&, const void*), const void* context) {
    auto* node = identities_.lower_bound(0);
    while (node) {
        const auto next = node->key + 1;
        auto* b = binding(node);
        if (matches(*b->file, context))
            drop(*b);
        node = identities_.lower_bound(next);
    }
}

void Pool::withdraw_process(user::Process& process) {
    while (auto* b = binding(first_for(identities_, uintptr_t(&process))))
        drop(*b);
}

void Pool::withdraw_description(vfs::File& file) {
    withdraw_matching(
        [](const vfs::File& candidate, const void* target) { return &candidate == target; }, &file);
}

void Pool::retire_process(user::Process& process) {
    {
        LockedIrq guard(index_lock_);
        if (!first_for(identities_, uintptr_t(&process)))
            return;
    }
    // The image gate or dying flag excludes new published enrollments.
    Guard guard(backend_);
    withdraw_process(process);
}

void Pool::retire_files(vfs::Files& files, int descriptor) {
    if (!__atomic_load_n(&files.service_bindings, __ATOMIC_ACQUIRE))
        return;
    const auto owner = uintptr_t(&files);
    const auto find = [&] {
        return descriptor < 0 ? first_for(descriptors_, owner)
                              : descriptors_.find(key(owner, unsigned(descriptor)));
    };
    {
        LockedIrq guard(index_lock_);
        if (!find())
            return;
    }
    // Files enrollment excludes a new matching binding while the gate drops it.
    Guard guard(backend_);
    while (auto* b = binding(find()))
        drop(*b);
}

long Pool::enroll(user::Process& process, unsigned descriptor, uintptr_t output, Export export_to) {
    if (descriptor >= vfs::max_descriptors)
        return -TU_EBADF;
    Enrollment enrollment(*process.files);

    struct FilePin {
        vfs::File* file = nullptr;

        ~FilePin() {
            vfs::put(file);
        }
    } pinned;

    if (const auto error = vfs::get(*process.files, descriptor, 0, pinned.file))
        return error;
    // Classify the immutable description before entering any provider gate.
    // A worker's diagnostic/IPC I/O must not wait for its own attachment RPC.
    if (!backend_.matches(*pinned.file))
        return -TU_ENOTSUP;
    Guard guard(backend_);
    if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&process.space->process_owners, __ATOMIC_ACQUIRE) != 1 ||
        __atomic_load_n(&process.files->process_owners, __ATOMIC_ACQUIRE) != 1)
        return -TU_ENOTSUP;
    const auto description = key(uintptr_t(process.files), descriptor);
    if (auto* existing = binding(descriptors_.find(description))) {
        if (existing->process != &process ||
            !__atomic_load_n(&existing->control->open, __ATOMIC_ACQUIRE))
            drop(*existing);
        else if (!backend_.eligible(process, *existing->file)) {
            drop(*existing);
            return -TU_ENOTSUP;
        } else
            return export_to(process, output, backend_.interface, descriptor, existing->identity,
                             existing->client_address[0]);
    }
    auto* file = pinned.file;
    uint64_t descriptor_rights = 0;
    const auto flags = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE);
    vfs::rights_get(*process.files, descriptor, descriptor_rights);
    unsigned rights = 0;
    if ((flags & TU_O_ACCMODE) != TU_O_WRONLY && (descriptor_rights & TU_RIGHT_READ))
        rights |= TU_RIGHT_READ;
    if ((flags & TU_O_ACCMODE) != TU_O_RDONLY && (descriptor_rights & TU_RIGHT_WRITE))
        rights |= TU_RIGHT_WRITE;
    if (!backend_.eligible(process, *file) || !rights)
        return -TU_ENOTSUP;
    if (!next_identity_)
        return -TU_EOVERFLOW;
    auto* storage = ipc::funded::allocate(sizeof(Binding), alignof(Binding),
                                          backend_.group_lane ? 0 : 3 * 4096);
    if (!storage)
        return -TU_ENOMEM;
    auto* b = new (storage) Binding{};
    b->identity = next_identity_++;
    b->file = file;
    pinned.file = nullptr; // The binding now owns the description pin.
    b->files = process.files;
    vfs::retain(*b->files);
    b->client = process.space;
    user::retain_space(*b->client);
    b->process = &process;
    b->descriptor = int(descriptor);
    b->server = backend_.pin_owner(*file, b->incarnation);
    long result = -TU_ENOMEM;
    bool okay = false;
    if (b->server && backend_.group_lane) {
        unsigned lane = 0;
        const auto lanes = backend_.group_lane(*file, lane);
        okay = lane < lanes && prepare_group(*b, lanes, lane);
    } else if (b->server) {
#if TUNIX_SELF_TESTS
        b->physical = test_no_backing_ ? 0 : memory::pages.allocate(3);
#else
        b->physical = memory::pages.allocate(3);
#endif
        if (b->physical) {
            auto* bytes = reinterpret_cast<uint8_t*>(memory::direct_base + b->physical);
            for (unsigned i = 0; i < 3 * 4096; ++i)
                bytes[i] = 0;
            okay = true;
            b->completion = reinterpret_cast<uint32_t*>(bytes + 8192);
            for (unsigned i = 0; i < 3 && okay; ++i) {
                b->client_address[i] =
                    user::reserve_service_mapping(*b->client, b->physical + i * 4096, 4096, b);
                b->server_address[i] =
                    user::reserve_service_mapping(*b->server, b->physical + i * 4096, 4096, b);
                okay = b->client_address[i] && b->server_address[i] &&
                       user::prepare_service_mapping_close(*b->client, b->client_address[i], b) &&
                       user::prepare_service_mapping_close(*b->server, b->server_address[i], b) &&
                       user::activate_service_mapping(*b->client, b->client_address[i], b,
                                                      user::read |
                                                          (i == 1 ? unsigned(user::write) : 0u)) &&
                       user::activate_service_mapping(*b->server, b->server_address[i], b,
                                                      user::read |
                                                          (i == 2 ? unsigned(user::write) : 0u));
            }
        }
    }
    {
        if (okay) {
            auto* control =
                reinterpret_cast<tunix_service_control_page*>(memory::direct_base + b->physical);
            control->identity = b->identity;
            control->request_address = b->client_address[1];
            control->response_address = b->client_address[2];
            control->descriptor = descriptor;
            control->rights = rights;
            control->flags = flags;
            control->protocol = backend_.metadata ? backend_.metadata(*file) : 0;
            {
                LockedIrq guard(index_lock_);
                b->control = control;
                if (!identities_.insert(b->identity_node, key(uintptr_t(&process), b->identity),
                                        b) ||
                    !descriptors_.insert(b->descriptor_node, description, b) ||
                    !by_provider_.insert(b->provider_node, key(b->incarnation, b->identity), b))
                    debug::panic("service-binding", "duplicate binding publication");
                if (auto** head = flag_mirrors(*b->file)) {
                    b->mirror = {&control->flags, *head, head};
                    if (*head)
                        (*head)->previous = &b->mirror.next;
                    *head = &b->mirror;
                }
            }
            // Even an uncertain attach reply requires coordinated retirement.
            b->attached = true;
            result = backend_.attach(*file, b->identity, b->incarnation, b->server_address);
            if (!result && !__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE)) {
                b->exposed = true; // Partial failed copyout may expose the address.
                if (b->group)
                    b->group->exposed = true;
                result = export_to(process, output, backend_.interface, descriptor, b->identity,
                                   b->client_address[0]);
                if (!result &&
                    (backend_.activate_file
                         ? backend_.activate_file(*b->file, b->incarnation, &control->open)
                         : backend_.activate(b->incarnation, &control->open))) {
                    b->charged = true;
                    __atomic_add_fetch(&b->files->service_bindings, 1u, __ATOMIC_RELEASE);
                    return 0;
                }
                if (!result)
                    result = -TU_EIO;
            }
        }
    }
    drop(*b);
    return result ? result : -TU_EIO;
}

// Retirement shares enrollment's lock order and prepaid inert mapping policy.
// The image gate at the syscall boundary excludes concurrent fork/exec.
void Pool::drop_window(Binding& b, Binding::Window& window, bool detached, bool transmit) {
    if (!window.physical)
        return;
    for (unsigned i = 0; i < (transmit ? 1u : 2u); ++i) {
        if (window.client[i] &&
            !(window.exposed ? user::close_service_mapping(*b.client, window.client[i], &b)
                             : user::revoke_service_mapping(*b.client, window.client[i], &b)))
            debug::panic("socket-window", "client mapping retirement");
        if (window.server[i] &&
            !(detached ? user::revoke_service_mapping(*b.server, window.server[i], &b)
                       : user::close_service_mapping(*b.server, window.server[i], &b)))
            debug::panic("socket-window", "provider mapping retirement");
        window.client[i] = window.server[i] = 0;
    }
    memory::pages.release(window.physical, window.pages + !transmit);
    user::workload::release_memory(window.payer, (window.pages + !transmit) * 4096,
                                   ipc::funded::flags);
    window = {};
}

long Pool::window(user::Process& process, uint64_t identity, unsigned demand, bool transmit) {
    namespace rx = ::network::receive;
    static_assert(sizeof(tunix_service_control_page) <= control_stride);
    if (!backend_.attach_window || !demand)
        return -TU_ENOTSUP;
    Enrollment enrollment(*process.files);
    Guard gate(backend_);
    Binding* b;
    {
        LockedIrq guard(index_lock_);
        b = find({this, &process, identity, 0});
    }
    if (!b || !b->control || !__atomic_load_n(&b->control->open, __ATOMIC_ACQUIRE) ||
        !(b->control->rights & (transmit ? TU_RIGHT_WRITE : TU_RIGHT_READ)) ||
        (b->control->protocol != 1 && b->control->protocol != 5) ||
        !backend_.eligible(process, *b->file))
        return -TU_ENOTSUP;
    auto& window = transmit ? b->tx : b->rx;
    if (window.physical)
        return transmit ? long(window.client[0] | window.pages) : 0;
    window.pages = rx::pages_for(demand);
    const auto cost = (window.pages + !transmit) * rx::page;
    if (!user::workload::reserve_memory(process.controller, cost, ipc::funded::flags))
        return -TU_ENOMEM;
    window.physical = memory::pages.allocate(window.pages + !transmit);
    if (!window.physical) {
        user::workload::release_memory(process.controller, cost, ipc::funded::flags);
        return -TU_ENOMEM;
    }
    window.payer = process.controller;
    auto* bytes = reinterpret_cast<uint8_t*>(memory::direct_base + window.physical);
    __builtin_memset(bytes, 0, (window.pages + !transmit) * rx::page);
    if (!transmit)
        reinterpret_cast<rx::Cursor*>(bytes)->position = rx::closed;
    for (unsigned i = 0; i < (transmit ? 1u : 2u); ++i) {
        const auto physical = window.physical + i * rx::page;
        const auto size = (transmit || i ? window.pages : 1) * rx::page;
        auto map = [&](user::Space& space, uintptr_t& address, bool writable) {
            address = user::reserve_service_mapping(space, physical, size, b);
            return address && user::prepare_service_mapping_close(space, address, b) &&
                   user::activate_service_mapping(
                       space, address, b, user::read | (writable ? unsigned(user::write) : 0u));
        };
        if (!map(*b->client, window.client[i], !i) ||
            !map(*b->server, window.server[i], !transmit)) {
            drop_window(*b, window, true, transmit);
            return -TU_ENOMEM;
        }
    }
    const long result = backend_.attach_window(*b->file, identity, window.server[0],
                                               window.server[1], window.pages, transmit);
    if (result) {
        // A lost reply may have exposed provider pointers. Ordinary binding
        // detach coordinates their lifetime, retaining inert aliases on doubt.
        if (result != -TU_EBUSY)
            drop(*b);
        else
            drop_window(*b, window, true, transmit);
        return result;
    }
    window.exposed = true;
    if (transmit)
        return long(window.client[0] | window.pages);
    b->control->receive_cursor = window.client[0];
    __atomic_store_n(&b->control->receive_data, window.client[1] | window.pages, __ATOMIC_RELEASE);
    return 0;
}

long Pool::release(user::Process& process, uint64_t identity) {
    Enrollment enrollment(*process.files);
    Guard backend(backend_);
    Binding* binding;
    {
        LockedIrq guard(index_lock_);
        binding = find({this, &process, identity, 0});
    }
    if (!binding)
        return -TU_ENOENT;
    drop(*binding);
    return 0;
}

long Pool::wait(user::Process& process, uint64_t identity, uint32_t sequence, bool kick_only) {
    Wait wait{this, &process, identity, sequence};
    uint64_t notification_key = 0, incarnation = 0;
    unsigned lane = 0;
    {
        LockedIrq guard(index_lock_);
        auto* b = find(wait);
        if (!b || !__atomic_load_n(&b->control->open, __ATOMIC_ACQUIRE))
            return -TU_EIO;
        if (!kick_only) {
            if (!sequence)
                return -TU_EINVAL;
            const auto published = __atomic_load_n(Pool::sequence(*b), __ATOMIC_ACQUIRE);
            if (published >= sequence)
                return published == sequence ? 0 : -TU_EIO;
            // Pair with the provider's store/load fence after publishing a reply.
            // Concurrent service waits on the same binding retain their own count.
            __atomic_add_fetch(&b->control->waiter, 1u, __ATOMIC_SEQ_CST);
        }
        incarnation = b->incarnation;
        lane = b->lane;
        if (backend_.notification_key)
            notification_key = backend_.notification_key(*b->file);
    }
    if (backend_.kick_lane)
        backend_.kick_lane(incarnation, lane);
    else if (backend_.notification_key && backend_.kick_key)
        backend_.kick_key(notification_key);
    else
        backend_.kick();
    if (kick_only)
        return 0;
    const auto status = completions_.wait(complete, &wait, clock::now() + 5000000000ull);
    LockedIrq guard(index_lock_);
    auto* b = find(wait);
    if (!b)
        return -TU_EIO;
    __atomic_sub_fetch(&b->control->waiter, 1u, __ATOMIC_RELEASE);
    return status == thread::WaitResult::ready &&
                   __atomic_load_n(&b->control->open, __ATOMIC_ACQUIRE) &&
                   __atomic_load_n(Pool::sequence(*b), __ATOMIC_ACQUIRE) == wait.sequence
               ? 0
               : -TU_EIO;
}
}
