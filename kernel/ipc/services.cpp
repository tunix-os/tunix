// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ipc.hpp>
#include <kernel/device_runtime.hpp>
#include <tunix/display_inventory.h>
#include <kernel/object_index.hpp>
#include <tunix/render_allocation.h>
#include <tunix/render_completion.h>
#include <kernel/cap_profile.hpp>
#include <kernel/heap.hpp>
#include <kernel/ipc_name.hpp>
#include <kernel/usb/seat.hpp>
#include <kernel/usb/audio.hpp>
#include "../proc/user_internal.hpp"
#include <new>
#include <tunix/service.h>
#include <tunix/audio_protocol.h>

namespace kernel::ipc {
namespace {
// An ordinary caller cannot exhaust the metadata pool used for signed
// provider publication and replacement. Both pools account allocated bytes.
SocketMemoryBudget private_discovery_memory, controlled_discovery_memory;

SocketMemoryBudget& discovery_memory(service_image::Role role) {
    return role == service_image::Role::none ? private_discovery_memory
                                             : controlled_discovery_memory;
}

struct Scope {
    unsigned references = 1;
    uint32_t uid;
    SpinLock lock;
    IpcNames names; // Weak references, protected through removal.
    // Only the controlled-launch factory sets this immutable publication owner.
    // No raw process pointer survives here; PID lookup must also match incarnation.
    int32_t publisher = 0;
    uint64_t incarnation = 0, image = 0;
    service_image::Role role = service_image::Role::none;
    const char* endpoint = nullptr; // Permanent compiled launch description.
};

// Private rendezvous inherited by clients. It owns one scope file, never a
// process or descriptor table. Nontransferability prevents IPC reference cycles.
// Only the signed users role can publish this rendezvous. Hold one File pin
// while its listener is registered. Clients capture an incarnation at exec.
SpinLock account_lock;
vfs::File* account_scope = nullptr;
// Only the signed mixer publishes this root. Each connect snapshots the
// provider incarnation. Replacing a root never retargets an existing stream.
vfs::File* audio_scope = nullptr;

struct Directory {
    SpinLock lock;
    vfs::File* current = nullptr;
    int32_t supervisor;
    uint64_t incarnation, image;
    service_instance::DeviceIdentity device{}; // Immutable supervised hardware binding.
    int32_t recipient = 0;
    service_image::Role recipient_role = service_image::Role::none;
    uint64_t recipient_incarnation = 0, recipient_image = 0;
    uint64_t display_grant = 0;
};

constexpr size_t directory_charge = sizeof(Directory) + sizeof(vfs::File);

void release_directory(vfs::File& file) {
    auto* directory = static_cast<Directory*>(file.context);
    vfs::put(directory->current);
    directory->~Directory();
    memory::deallocate(directory);
    controlled_discovery_memory.uncharge(directory_charge);
}

vfs::File* current_scope(Directory& directory) {
    LockedIrq guard(directory.lock);
    auto* file = directory.current;
    __atomic_add_fetch(&file->references, 1u, __ATOMIC_RELAXED);
    return file;
}

bool publisher_is(const Scope& scope, user::Process& p) {
    return !scope.publisher || (scope.publisher == p.pid && scope.incarnation == p.incarnation &&
                                scope.image == __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE) &&
                                user::active_service_role(p) == scope.role);
}

bool publisher_live(const Scope& scope) {
    if (!scope.publisher) {
        return true;
    }
    auto* p = user::lookup(scope.publisher);
    if (!p) {
        return false;
    }
    const bool valid = publisher_is(scope, *p);
    user::put(*p);
    return valid;
}

// Render discovery holds a weak listener entry and pins its scope under this
// lock. A replacement has a fresh incarnation and cannot acquire old clients.
SpinLock render_lock;
ObjectIndex render_providers;

struct Listener {
    ObjectNode render_node{};
    vfs::File* render_scope{};
    unsigned references = 1;
    Scope* scope;
    IpcName name;
    IpcNames::Key key;
    tunix_ucred identity;
    tunix_login_peer login;
    TransportKind kind;
    SpinLock lock;
    bool published = false, closed = false, accepting = false;
    unsigned count = 0, backlog;
    vfs::File* pending = nullptr;
    vfs::File** tail = &pending;
    thread::WaitQueue changed;
    PollSource events;
};

void put(Scope& scope) {
    if (!__atomic_sub_fetch(&scope.references, 1u, __ATOMIC_ACQ_REL)) {
        const auto files = scope.role == service_image::Role::none ? 1 : 2;
        discovery_memory(scope.role).uncharge(sizeof(Scope) + files * sizeof(vfs::File));
        memory::deallocate(&scope);
    }
}

void put(Listener& listener) {
    if (!__atomic_sub_fetch(&listener.references, 1u, __ATOMIC_ACQ_REL)) {
        discovery_memory(listener.scope->role)
            .uncharge(sizeof(Listener) + listener.name.length + 1 + sizeof(vfs::File));
        put(*listener.scope);
        memory::deallocate(&listener);
    }
}

void notify(Listener& listener) {
    listener.changed.wake_all();
    listener.events.notify();
}

bool matches(const char* name, const char* endpoint) {
    while (*name && *name == *endpoint) {
        ++name;
        ++endpoint;
    }
    return *name == *endpoint;
}

void release_scope(vfs::File& file) {
    put(*static_cast<Scope*>(file.context));
}

void release_listener(vfs::File& file) {
    auto& listener = *static_cast<Listener*>(file.context);
    // Remove the weak name before dropping the listener's base reference.
    {
        LockedIrq guard(listener.scope->lock);
        if (listener.published)
            listener.scope->names.remove(listener.name, listener.key);
        if (listener.render_scope) {
            LockedIrq render_guard(render_lock);
            render_providers.remove(listener.render_node);
        }
    }
    vfs::put(listener.render_scope);
    vfs::File* pending;
    {
        LockedIrq guard(listener.lock);
        listener.closed = true;
        pending = listener.pending;
        listener.pending = nullptr;
        listener.tail = &listener.pending;
        listener.count = 0;
    }
    notify(listener);
    while (pending) {
        auto* next = transport_pending_link(*pending);
        vfs::put(pending);
        pending = next;
    }
    put(listener);
}

unsigned listener_ready(vfs::File& file) {
    auto& listener = *static_cast<Listener*>(file.context);
    LockedIrq guard(listener.lock);
    return listener.closed ? TU_POLLHUP : listener.count ? TU_POLLIN : 0;
}

PollSource* listener_source(vfs::File& file) {
    return &static_cast<Listener*>(file.context)->events;
}

const vfs::Operations scope_operations{nullptr, nullptr, nullptr, release_scope};
const vfs::Operations directory_operations{nullptr, nullptr, nullptr, release_directory};
const vfs::Operations delegation_operations{nullptr, nullptr, nullptr, release_directory,
                                            nullptr, nullptr, nullptr, false,
                                            false,   nullptr, true};
const vfs::Operations publication_operations{nullptr, nullptr, nullptr, release_scope,
                                             nullptr, nullptr, nullptr, false,
                                             false,   nullptr, true};
const vfs::Operations listener_operations{nullptr,          nullptr,        nullptr,
                                          release_listener, listener_ready, listener_source};
const vfs::Operations service_listener_operations{
    nullptr, nullptr, nullptr, release_listener, listener_ready, listener_source, nullptr, false,
    false,   nullptr, true};

vfs::File* make_file(const vfs::Operations& operations, void* context, unsigned flags) {
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage)
        return nullptr;
    auto* file = new (storage) vfs::File{};
    file->operations = &operations;
    file->context = context;
    file->flags = TU_O_RDWR | (flags & TU_O_NONBLOCK);
    return file;
}

long make_directory(const vfs::Operations& operations, vfs::File*& file) {
    file = nullptr;
    if (!controlled_discovery_memory.charge(directory_charge))
        return -TU_ENFILE;
    auto* storage = memory::allocate(sizeof(Directory), alignof(Directory));
    if (storage)
        file = make_file(operations, storage, 0);
    if (!file) {
        memory::deallocate(storage);
        controlled_discovery_memory.uncharge(directory_charge);
        return -TU_ENOMEM;
    }
    new (storage) Directory{};
    return 0;
}

long get_scope(int descriptor, uint64_t rights, vfs::File*& file,
               tunix_service_peer* delegated = nullptr, uint64_t* display_grant = nullptr) {
    if (delegated)
        *delegated = {};
    auto error = vfs::get(*user::current_task()->process->files, descriptor, rights, file);
    if (error)
        return error;
    if (file->operations == &directory_operations || file->operations == &delegation_operations) {
        auto& directory = *static_cast<Directory*>(file->context);
        if (file->operations == &delegation_operations) {
            auto& recipient = *user::current_task()->process;
            if (rights != TU_RIGHT_LOOKUP || directory.recipient != recipient.pid ||
                directory.recipient_incarnation != recipient.incarnation ||
                directory.recipient_image !=
                    __atomic_load_n(&recipient.image_epoch, __ATOMIC_ACQUIRE) ||
                user::active_service_role(recipient) != directory.recipient_role) {
                vfs::put(file);
                file = nullptr;
                return -TU_EPERM;
            }
            if (directory.display_grant &&
                !usb::seat::current_display_grant(directory.display_grant)) {
                vfs::put(file);
                file = nullptr;
                return -TU_ESTALE;
            }
            if (display_grant)
                *display_grant = directory.display_grant;
            if (delegated) {
                const auto flags =
                    directory.recipient_role == service_image::Role::none
                        ? TUNIX_SERVICE_PEER_DISPLAY
                    : (directory.recipient_role == service_image::Role::audio_driver ||
                       directory.recipient_role == service_image::Role::usb_audio_driver)
                        ? TUNIX_SERVICE_PEER_AUDIO
                        : TUNIX_SERVICE_PEER_DELEGATED;
                *delegated = {uint32_t(directory.recipient_role), flags, recipient.incarnation,
                              directory.recipient_image, 0};
            }
        }
        auto* current = current_scope(directory);
        auto& caller = *user::current_task()->process;
        if (delegated && !delegated->flags && directory.supervisor == caller.pid &&
            directory.incarnation == caller.incarnation &&
            directory.image == __atomic_load_n(&caller.image_epoch, __ATOMIC_ACQUIRE) &&
            user::active_service_role(caller) == service_image::Role::init &&
            (static_cast<Scope*>(current->context)->role == service_image::Role::network ||
             static_cast<Scope*>(current->context)->role == service_image::Role::users ||
             static_cast<Scope*>(current->context)->role == service_image::Role::storage ||
             static_cast<Scope*>(current->context)->role == service_image::Role::gpu_driver))
            *delegated = {TU_ROLE_INIT, TUNIX_SERVICE_PEER_SUPERVISOR, caller.incarnation,
                          directory.image, 0};
        if (delegated && !delegated->flags && directory.supervisor == caller.pid &&
            directory.incarnation == caller.incarnation &&
            directory.image == __atomic_load_n(&caller.image_epoch, __ATOMIC_ACQUIRE) &&
            user::active_service_role(caller) == service_image::Role::network &&
            static_cast<Scope*>(current->context)->role == service_image::Role::dns_https)
            *delegated = {TU_ROLE_NETWORK, TUNIX_SERVICE_PEER_SUPERVISOR, caller.incarnation,
                          directory.image, 0};
        vfs::put(file);
        file = current;
    }
    if (file->operations != &scope_operations && file->operations != &publication_operations) {
        vfs::put(file);
        file = nullptr;
        return -TU_EINVAL;
    }
    if ((rights & TU_RIGHT_WRITE) &&
        !publisher_is(*static_cast<Scope*>(file->context), *user::current_task()->process)) {
        vfs::put(file);
        file = nullptr;
        return -TU_EPERM;
    }
    return 0;
}
}

long create_service_scope(user::Process& p, vfs::File*& publication, vfs::File*& connection) {
    publication = connection = nullptr;
    const auto role = user::active_service_role(p);
    const auto* entry = service_policy::launch(role);
    if (!entry) {
        return -TU_EPERM;
    }
    const auto uid = user::credentials(p).user.real;
    constexpr size_t charged = sizeof(Scope) + 2 * sizeof(vfs::File);
    auto& memory_budget = discovery_memory(role);
    if (!memory_budget.charge(charged)) {
        return -TU_ENFILE;
    }
    auto* storage = memory::allocate(sizeof(Scope), alignof(Scope));
    if (!storage) {
        memory_budget.uncharge(charged);
        return -TU_ENOMEM;
    }
    auto& scope = *new (storage) Scope{};
    scope.uid = uid;
    scope.publisher = p.pid;
    scope.incarnation = p.incarnation;
    scope.image = p.image_epoch;
    scope.role = role;
    scope.endpoint = entry->endpoint;
    publication = make_file(publication_operations, &scope, 0);
    if (!publication) {
        put(scope);
        return -TU_ENOMEM;
    }
    ++scope.references;
    connection = make_file(scope_operations, &scope, 0);
    if (!connection) {
        put(scope);
        vfs::put(publication);
        publication = nullptr;
        return -TU_ENOMEM;
    }
    vfs::File* file;
    if (const auto error = make_directory(directory_operations, file)) {
        vfs::put(connection);
        vfs::put(publication);
        publication = connection = nullptr;
        return error;
    }
    auto& supervisor = *user::current_task()->process;
    auto* directory = static_cast<Directory*>(file->context);
    directory->current = connection;
    directory->supervisor = supervisor.pid;
    directory->incarnation = supervisor.incarnation;
    directory->image = supervisor.image_epoch;
    directory->device = user::service_device_identity(p);
    connection = file;
    return 0;
}

static long create_delegation(user::Process& recipient, int descriptor, vfs::File*& result,
                              service_image::Role recipient_role, service_image::Role provider_role,
                              service_instance::DeviceIdentity* device) {
    result = nullptr;
    if (device)
        *device = {};
    auto& caller = *user::current_task()->process;
    const auto caller_role = user::active_service_role(caller);
    const bool policy = caller_role == service_image::Role::display_policy &&
                        provider_role == service_image::Role::gpu_driver &&
                        (recipient_role == service_image::Role::terminal ||
                         recipient_role == service_image::Role::none);
    if ((!policy && caller_role != service_image::Role::init) ||
        user::active_service_role(recipient) != recipient_role)
        return -TU_EPERM;
    uint64_t display_grant = 0;
    if (policy && recipient_role == service_image::Role::none) {
        display_grant = usb::seat::display_grant(caller, recipient);
        if (!display_grant)
            return -TU_EPERM;
    }
    vfs::File* source = nullptr;
    if (auto error = vfs::get(*caller.files, descriptor, TU_RIGHT_LOOKUP, source))
        return error;
    if (source->operations != (policy ? &delegation_operations : &directory_operations)) {
        vfs::put(source);
        return -TU_EPERM;
    }
    auto& original = *static_cast<Directory*>(source->context);
    const bool owner = policy ? original.recipient == caller.pid &&
                                    original.recipient_incarnation == caller.incarnation &&
                                    original.recipient_image == caller.image_epoch &&
                                    original.recipient_role == caller_role
                              : original.supervisor == caller.pid &&
                                    original.incarnation == caller.incarnation &&
                                    original.image == caller.image_epoch;
    if (!owner || ((provider_role == service_image::Role::nic_driver ||
                    provider_role == service_image::Role::gpu_driver)
                       ? !original.device.valid()
                       : !original.device.empty())) {
        vfs::put(source);
        return -TU_EPERM;
    }
    auto* snapshot = current_scope(original);
    auto& scope = *static_cast<Scope*>(snapshot->context);
    if (scope.role != provider_role || !publisher_live(scope)) {
        vfs::put(snapshot);
        vfs::put(source);
        return -TU_ECONNREFUSED;
    }
    vfs::File* file;
    if (const auto error = make_directory(delegation_operations, file)) {
        vfs::put(snapshot);
        vfs::put(source);
        return error;
    }
    auto* directory = static_cast<Directory*>(file->context);
    directory->current = snapshot;
    directory->device = original.device;
    if (device)
        *device = original.device;
    directory->recipient = recipient.pid;
    directory->recipient_role = recipient_role;
    directory->recipient_incarnation = recipient.incarnation;
    directory->recipient_image = recipient.image_epoch;
    directory->display_grant = display_grant;
    // No supervisor fields: this snapshot cannot replace or follow its provider.
    vfs::put(source);
    result = file;
    return 0;
}

long create_nic_delegation(user::Process& recipient, int descriptor, vfs::File*& result,
                           service_instance::DeviceIdentity& device) {
    return create_delegation(recipient, descriptor, result, service_image::Role::network,
                             service_image::Role::nic_driver, &device);
}

long create_unlock_delegation(user::Process& caller, vfs::File*& result) {
    if (user::active_service_role(caller) != service_image::Role::display_policy)
        return -TU_EPERM;
    vfs::File* snapshot;
    {
        LockedIrq guard(account_lock);
        if (!account_scope)
            return -TU_ECONNREFUSED;
        snapshot = account_scope;
        __atomic_add_fetch(&snapshot->references, 1u, __ATOMIC_RELAXED);
    }
    if (auto error = make_directory(delegation_operations, result)) {
        vfs::put(snapshot);
        return error;
    }
    auto& directory = *static_cast<Directory*>(result->context);
    directory.current = snapshot;
    directory.recipient = caller.pid;
    directory.recipient_role = service_image::Role::display_policy;
    directory.recipient_incarnation = caller.incarnation;
    directory.recipient_image = caller.image_epoch;
    return 0;
}

long create_gpu_delegation(user::Process& recipient, int descriptor, vfs::File*& result) {
    if (usb::seat::protected_login())
        return -TU_EACCES;
    return create_delegation(recipient, descriptor, result, service_image::Role::terminal,
                             service_image::Role::gpu_driver, nullptr);
}

long create_display_policy_delegation(user::Process& recipient, int descriptor,
                                      vfs::File*& result) {
    return create_delegation(recipient, descriptor, result, service_image::Role::display_policy,
                             service_image::Role::gpu_driver, nullptr);
}

long create_compositor_delegation(user::Process& recipient, int descriptor, vfs::File*& result) {
    return create_delegation(recipient, descriptor, result, service_image::Role::none,
                             service_image::Role::gpu_driver, nullptr);
}

long create_user_delegation(user::Process& recipient, int descriptor, vfs::File*& result) {
    return create_delegation(recipient, descriptor, result, service_image::Role::storage,
                             service_image::Role::users, nullptr);
}

long prepare_service_restart(int descriptor, uint32_t role, vfs::File*& retained,
                             service_instance::DeviceIdentity& device) {
    retained = nullptr;
    device = {};
    auto& caller = *user::current_task()->process;
    vfs::File* file;
    const auto error = vfs::get(*caller.files, descriptor, TU_RIGHT_LOOKUP, file);
    if (error) {
        return error;
    }
    long result = -TU_EPERM;
    if (file->operations == &directory_operations) {
        auto& directory = *static_cast<Directory*>(file->context);
        auto* current = current_scope(directory);
        auto& scope = *static_cast<Scope*>(current->context);
        if (directory.supervisor == caller.pid && directory.incarnation == caller.incarnation &&
            directory.image == caller.image_epoch && uint32_t(scope.role) == role) {
            result = publisher_live(scope) ? -TU_EBUSY : 0;
            if (!result)
                device = directory.device;
        }
        vfs::put(current);
    }
    if (result) {
        vfs::put(file);
    } else {
        retained = file;
    }
    return result;
}

void replace_service_scope(vfs::File& retained, vfs::File& prepared) {
    // Both files are pinned. Only the original supervisor can write, serialized
    // by its image lock across preparation and descriptor commit. Readers pin a
    // snapshot under the short directory lock; old connections keep old peers.
    auto& destination = *static_cast<Directory*>(retained.context);
    auto& source = *static_cast<Directory*>(prepared.context);
    if (!(destination.device == source.device))
        debug::panic("service", "restart changed supervised device identity");
    LockedIrq guard(destination.lock);
    auto* old = destination.current;
    destination.current = source.current;
    source.current = old; // The unpublished temporary releases the old scope.
}

long service_provider(int descriptor, uint32_t role, user::Process*& result) {
    result = nullptr;
    vfs::File* file = nullptr;
    if (auto error = get_scope(descriptor, TU_RIGHT_LOOKUP, file))
        return error;
    auto& scope = *static_cast<Scope*>(file->context);
    long error = -TU_EPERM;
    if (scope.publisher && uint32_t(scope.role) == role) {
        auto* process = user::lookup(scope.publisher);
        if (process && publisher_is(scope, *process)) {
            result = process;
            error = 0;
        } else {
            if (process)
                user::put(*process);
            error = -TU_ECONNREFUSED;
        }
    }
    vfs::put(file);
    return error;
}

long network_delegate(uintptr_t address) {
    auto& caller = *user::current_task()->process;
    if (user::active_service_role(caller) != service_image::Role::init ||
        user::capability_mode(caller))
        return -TU_EPERM;
    tunix_network_delegate request{};
    if (!user::copy_from(*caller.space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    if (request.version != 1 || request.size != sizeof(request) || request.reserved ||
        request.descriptor != -1 || request.recipient)
        return -TU_EINVAL;
    user::Process* recipient = nullptr;
    auto error =
        service_provider(request.network_scope, uint32_t(service_image::Role::network), recipient);
    if (error)
        return error;
    // The only permitted nesting is init -> network. Network has no launch or
    // delegation authority and cannot take init's image gate in the reverse order.
    recipient->image_lock.lock();
    if (__atomic_load_n(&recipient->dying, __ATOMIC_ACQUIRE) ||
        user::active_service_role(*recipient) != service_image::Role::network)
        error = -TU_ECONNREFUSED;
    vfs::File* file = nullptr;
    service_instance::DeviceIdentity device{};
    if (!error)
        error = create_nic_delegation(*recipient, request.nic_scope, file, device);
    if (!error) {
        request.recipient = recipient->incarnation;

        struct Export {
            user::Process* caller;
            uintptr_t address;
            tunix_network_delegate* value;
        } out{&caller, address, &request};

        const vfs::Descriptor descriptor{file, TU_RIGHT_LOOKUP | TU_RIGHT_STAT, true};
        const auto installed = vfs::install_received(
            *recipient->files, &descriptor, 1, true,
            [](void* context, const int* descriptors, unsigned count) {
                auto& output = *static_cast<Export*>(context);
                if (count != 1)
                    return false;
                output.value->descriptor = descriptors[0];
                return user::copy_to(*output.caller->space, output.address, output.value,
                                     sizeof(*output.value));
            },
            &out);
        error = installed == 1 ? 0 : installed;
    }
    vfs::put(file);
    recipient->image_lock.unlock();
    user::put(*recipient);
    return error;
}

long service_query(int descriptor, uintptr_t output) {
    auto& caller = *user::current_task()->process;
    vfs::File* file;
    auto error = get_scope(descriptor, TU_RIGHT_LOOKUP, file);
    if (error) {
        return error;
    }
    auto& scope = *static_cast<Scope*>(file->context);
    if (!scope.publisher) {
        error = -TU_EINVAL;
    } else if (!publisher_live(scope)) {
        error = -TU_ECONNREFUSED;
    } else {
        const tunix_service_endpoint result{scope.publisher, scope.uid, scope.incarnation};
        error = user::copy_to(*caller.space, output, &result, sizeof(result)) ? 0 : -TU_EFAULT;
    }
    vfs::put(file);
    return error;
}

bool worker_scope(const vfs::File& file) {
    return file.operations == &scope_operations;
}

struct ImagePin {
    user::Process* process = nullptr;

    ~ImagePin() {
        if (process)
            process->image_lock.unlock();
    }
};

// A driver may discover additional pins or interfaces after entering
// capability mode. Bind one lookup descriptor while the namespace is
// accessible. No directory mutation can redirect it to a later mixer.
static long audio_driver_directory(user::Process& process) {
    process.image_lock.lock();
    ImagePin image{&process};
    const auto role = user::active_service_role(process);
    if (user::capability_mode(process) || (role != service_image::Role::audio_driver &&
                                           role != service_image::Role::usb_audio_driver))
        return -TU_EPERM;
    vfs::File* snapshot;
    {
        LockedIrq guard(account_lock);
        snapshot = audio_scope;
        if (!snapshot)
            return -TU_ECONNREFUSED;
        vfs::retain_file(*snapshot);
    }
    vfs::File* file;
    if (auto error = make_directory(delegation_operations, file)) {
        vfs::put(snapshot);
        return error;
    }
    auto& directory = *static_cast<Directory*>(file->context);
    directory.current = snapshot;
    directory.recipient = process.pid;
    directory.recipient_incarnation = process.incarnation;
    directory.recipient_image = process.image_epoch;
    directory.recipient_role = role;
    const auto descriptor = vfs::install_reference(*process.files, *file, true, TU_RIGHT_LOOKUP);
    vfs::put(file);
    return descriptor;
}

long service_scope(unsigned flags) {
    if ((flags & ~TU_O_CLOEXEC) == TU_USB_AUDIO_SCOPE)
        return usb::audio::directory();
    if ((flags & ~TU_O_CLOEXEC) == TU_AUDIO_DRIVER_SCOPE)
        return audio_driver_directory(*user::current_task()->process);
    if (flags & ~TU_O_CLOEXEC)
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    const auto uid = user::credentials(process).user.real;
    constexpr size_t charged = sizeof(Scope) + sizeof(vfs::File);
    if (!private_discovery_memory.charge(charged))
        return -TU_ENFILE;
    auto* storage = memory::allocate(sizeof(Scope), alignof(Scope));
    if (!storage) {
        private_discovery_memory.uncharge(charged);
        return -TU_ENOMEM;
    }
    auto& scope = *new (storage) Scope{};
    scope.uid = uid;
    auto* file = make_file(scope_operations, &scope, 0);
    if (!file) {
        put(scope);
        return -TU_ENOMEM;
    }
    const auto result = vfs::install_reference(*process.files, *file, flags & TU_O_CLOEXEC);
    vfs::put(file);
    return result;
}

long service_listen(int descriptor, uintptr_t address, unsigned type, unsigned backlog) {
    const unsigned flags = type & (TU_O_NONBLOCK | TU_O_CLOEXEC);
    type &= ~(TU_O_NONBLOCK | TU_O_CLOEXEC);
    if ((type != TU_SOCK_STREAM && type != TU_SOCK_SEQPACKET) || !backlog)
        return -TU_EINVAL;
    char name[ipc_name_bytes];
    auto& process = *user::current_task()->process;
    const auto length = read_ipc_name<false>(*process.space, address, name);
    if (length < 0)
        return length;
    const auto key = IpcNames::key(name, size_t(length));
    vfs::File* scope_file;
    const auto error = get_scope(descriptor, TU_RIGHT_WRITE, scope_file);
    if (error)
        return error;
    auto& scope = *static_cast<Scope*>(scope_file->context);
    const bool render = scope.role == service_image::Role::gpu_driver && matches(name, "render") &&
                        type == TU_SOCK_SEQPACKET;
    if ((render && !device::may_publish_render(process)) ||
        (scope.publisher && !render && !matches(name, scope.endpoint))) {
        vfs::put(scope_file);
        return -TU_EPERM; // The compiled private launch endpoint, not a global name grant.
    }
    const size_t bytes = sizeof(Listener) + size_t(length) + 1;
    const size_t charged = bytes + sizeof(vfs::File);
    auto& budget = discovery_memory(scope.role);
    if (!budget.charge(charged)) {
        vfs::put(scope_file);
        return -TU_ENFILE;
    }
    auto* storage = memory::allocate(bytes, alignof(Listener));
    if (!storage) {
        budget.uncharge(charged);
        vfs::put(scope_file);
        return -TU_ENOMEM;
    }
    auto& listener = *new (storage) Listener{};
    listener.scope = &scope;
    __atomic_add_fetch(&scope.references, 1u, __ATOMIC_RELAXED);
    auto* text = reinterpret_cast<char*>(&listener + 1);
    __builtin_memcpy(text, name, size_t(length) + 1);
    listener.name.text = text;
    listener.name.length = size_t(length);
    listener.name.owner = &listener;
    listener.key = key;
    user::login_peer_snapshot(process, listener.login);
    listener.identity = {int32_t(process.pid), listener.login.uid, listener.login.gid};
    listener.kind = type == TU_SOCK_STREAM ? TransportKind::stream : TransportKind::packet;
    listener.backlog = listen_backlog(backlog);
    auto* file = make_file(scope.publisher ? service_listener_operations : listener_operations,
                           &listener, flags);
    if (!file) {
        put(listener);
        vfs::put(scope_file);
        return -TU_ENOMEM;
    }

    struct Publish {
        Listener* listener;
        vfs::File* render_scope;
        long result;
    } publish{&listener, render ? scope_file : nullptr, -TU_EMFILE};

    const vfs::Descriptor entry{file, TU_RIGHT_ALL};
    const auto installed = vfs::install_received(
        *process.files, &entry, 1, flags & TU_O_CLOEXEC,
        [](void* p, const int* descriptors, unsigned count) {
            auto& publish = *static_cast<Publish*>(p);
            if (!count)
                return false;
            auto& listener = *publish.listener;
            LockedIrq guard(listener.scope->lock);
            auto& names = listener.scope->names;
            if (names.find(listener.key, listener.name.text, listener.name.length)) {
                publish.result = -TU_EADDRINUSE;
                return false;
            }
            if (publish.render_scope) {
                LockedIrq render_guard(render_lock);
                if (!render_providers.insert(listener.render_node, listener.scope->incarnation,
                                             &listener)) {
                    publish.result = -TU_EADDRINUSE;
                    return false;
                }
                listener.render_scope = publish.render_scope;
                __atomic_add_fetch(&listener.render_scope->references, 1u, __ATOMIC_RELAXED);
            }
            names.insert(listener.name, listener.key);
            listener.published = true;
            publish.result = descriptors[0];
            return true;
        },
        &publish);
    if (installed >= 0 && publish.result >= 0 &&
        (scope.role == service_image::Role::users || scope.role == service_image::Role::audio)) {
        vfs::File* previous;
        {
            LockedIrq guard(account_lock);
            auto& current = scope.role == service_image::Role::users ? account_scope : audio_scope;
            previous = current;
            __atomic_add_fetch(&scope_file->references, 1u, __ATOMIC_RELAXED);
            current = scope_file;
        }
        vfs::put(previous);
    }
    vfs::put(file);
    vfs::put(scope_file);
    return installed == -TU_EFAULT || installed >= 0 ? publish.result : installed;
}

long install_account_directory(vfs::Files& files, bool cloexec) {
    vfs::File* file;
    if (auto error = make_directory(directory_operations, file))
        return error;
    auto& directory = *static_cast<Directory*>(file->context);
    {
        LockedIrq guard(account_lock);
        if (account_scope) {
            vfs::retain_file(*account_scope);
            directory.current = account_scope;
        }
    }
    const auto fd = directory.current
                        ? vfs::install_reference(files, *file, cloexec, TU_RIGHT_LOOKUP)
                        : -TU_ECONNREFUSED;
    vfs::put(file);
    return fd;
}

long retain_storage_directory(vfs::Files& files, int source) {
    vfs::File* file;
    auto& caller = *user::current_task()->process;
    if (auto error = vfs::get(*caller.files, source, TU_RIGHT_LOOKUP, file))
        return error;
    long result = -TU_EPERM;
    if (file->operations == &directory_operations) {
        auto* scope = current_scope(*static_cast<Directory*>(file->context));
        if (static_cast<Scope*>(scope->context)->role == service_image::Role::storage)
            result = vfs::install_reference(files, *file, false, TU_RIGHT_LOOKUP);
        vfs::put(scope);
    }
    vfs::put(file);
    return result;
}

uint64_t account_incarnation() {
    LockedIrq guard(account_lock);
    return account_scope ? static_cast<Scope*>(account_scope->context)->incarnation : 0;
}

void retire_public_scope(user::Process& p) {
    vfs::File* retired = nullptr;
    {
        LockedIrq guard(account_lock);
        if (account_scope &&
            static_cast<Scope*>(account_scope->context)->incarnation == p.incarnation) {
            retired = account_scope;
            account_scope = nullptr;
        } else if (audio_scope &&
                   static_cast<Scope*>(audio_scope->context)->incarnation == p.incarnation) {
            retired = audio_scope;
            audio_scope = nullptr;
        }
    }
    vfs::put(retired);
}

// Return a pinned scope only for the render endpoint. Never route render
// authority through lookup of the driver's privileged display listener.
static long render_scope_for(const char* name, size_t length, vfs::File*& file) {
    if (length < 6 || __builtin_memcmp(name, "render", 6))
        return -TU_ENOENT;
    // Exact lookup never moves a stale request to a replacement. The
    // exclusive cursor is for standalone discovery only, including skipping
    // an unsupported command protocol without repeating a previous open.
    const bool next = length > 6 && name[6] == '+';
    uint64_t id = 0;
    if (length != 6) {
        if (length < 8 || (!next && name[6] != '.'))
            return -TU_ENOENT;
        for (size_t i = 7; i < length; ++i) {
            unsigned digit = unsigned(name[i] - '0');
            if (digit > 9 || id > (UINT64_MAX - digit) / 10)
                return -TU_EINVAL;
            id = id * 10 + digit;
        }
        if (!id)
            return -TU_EINVAL;
    }
    if (next && id == UINT64_MAX)
        return -TU_ENODEV;
    LockedIrq guard(render_lock);
    auto* node = render_providers.lower_bound(id + next);
    if (!node || (id && !next && node->key != id))
        return -TU_ENODEV;
    file = static_cast<Listener*>(node->object)->render_scope;
    __atomic_add_fetch(&file->references, 1u, __ATOMIC_RELAXED);
    return 0;
}

long service_connect(int descriptor, uintptr_t address, unsigned flags) {
    if (flags & ~(TU_O_NONBLOCK | TU_O_CLOEXEC))
        return -TU_EINVAL;
    char name[ipc_name_bytes];
    auto& process = *user::current_task()->process;
    auto length = read_ipc_name<false>(*process.space, address, name);
    if (length < 0)
        return length;
    long error = 0;
    vfs::File* scope_file;
    tunix_service_peer delegated{};
    uint64_t display_grant = 0;
    if (descriptor == TU_AUDIO_SCOPE || descriptor == TU_AUDIO_SEAT_SCOPE) {
        const auto role = user::active_service_role(process);
        if (user::capability_mode(process) || role != service_image::Role::none ||
            !matches(name, TU_AUDIO_SERVICE))
            return -TU_EPERM;
        LockedIrq guard(account_lock);
        if (!audio_scope)
            return -TU_ECONNREFUSED;
        scope_file = audio_scope;
        vfs::retain_file(*scope_file);
        delegated = {uint32_t(role), TUNIX_SERVICE_PEER_AUDIO, process.incarnation,
                     process.image_epoch, 0};
    } else if (descriptor == TU_RENDER_SCOPE) {
        if (user::capability_mode(process) ||
            user::active_service_role(process) != service_image::Role::none)
            return -TU_EPERM;
        if (auto result = render_scope_for(name, size_t(length), scope_file))
            return result;
        name[6] = 0;
        length = 6;
        delegated = {0, TUNIX_SERVICE_PEER_RENDER, process.incarnation, process.image_epoch, 0};
    } else if (descriptor == TU_CAP_PROFILE_SCOPE) {
        auto& caller = *user::current_task()->process;
        auto* grant = caller.space->cap_generation;
        if (!grant || !(grant->spec.service_flags & TU_CAP_REMOTE_AUTH) ||
            !grant->admits(user::credentials(caller).user.effective))
            return -TU_EPERM;
        LockedIrq guard(account_lock);
        if (!account_scope ||
            static_cast<Scope*>(account_scope->context)->incarnation != caller.space->cap_accounts)
            return -TU_ECONNREFUSED;
        scope_file = account_scope;
        __atomic_add_fetch(&scope_file->references, 1u, __ATOMIC_RELAXED);
        const unsigned peer_flags =
            TUNIX_SERVICE_PEER_REMOTE_AUTH | ((grant->spec.service_flags & TU_CAP_SESSION_MONITOR)
                                                  ? TUNIX_SERVICE_PEER_SESSION_MONITOR
                                                  : 0u);
        delegated = {0, peer_flags, caller.incarnation, caller.image_epoch, 0};
    } else
        error = get_scope(descriptor, TU_RIGHT_LOOKUP, scope_file, &delegated, &display_grant);
    if (error)
        return error;
    if (delegated.flags == TUNIX_SERVICE_PEER_DISPLAY &&
        (length != sizeof("display") - 1 ||
         __builtin_memcmp(name, "display", sizeof("display") - 1))) {
        vfs::put(scope_file);
        return -TU_EPERM;
    }
    const auto key = IpcNames::key(name, size_t(length));

    // A delegated connection cannot wait on provider backlog while holding the
    // image gate. Explicit nonblocking setup permits bounded caller retries.
    ImagePin image;

    if (delegated.flags) {
        if (!(flags & TU_O_NONBLOCK)) {
            vfs::put(scope_file);
            return -TU_EINVAL;
        }
        auto& caller = *user::current_task()->process;
        caller.image_lock.lock();
        image.process = &caller;
        if (__atomic_load_n(&caller.dying, __ATOMIC_ACQUIRE) ||
            ((delegated.flags == TUNIX_SERVICE_PEER_RENDER ||
              (delegated.flags == TUNIX_SERVICE_PEER_AUDIO && descriptor < 0)) &&
             user::capability_mode(caller)) ||
            caller.image_epoch != delegated.image ||
            uint32_t(user::active_service_role(caller)) != delegated.role) {
            vfs::put(scope_file);
            return -TU_EPERM;
        }
        if (descriptor == TU_AUDIO_SCOPE && user::confinement::active(caller))
            delegated.flags |= TUNIX_SERVICE_PEER_AUDIO_PLAY_ONLY;
        if (descriptor == TU_AUDIO_SEAT_SCOPE) {
            tunix_login_peer peer{};
            user::login_peer_snapshot(caller, peer);
            // Authority only on a connection made for the active physical
            // login. Ordinary playback remains independent of VT switches.
            if (peer.uid == peer.real_uid && peer.uid == peer.login.uid)
                display_grant = usb::seat::desktop_epoch(peer.login.identity, peer.uid);
            if (display_grant) {
                delegated.flags |= TUNIX_SERVICE_PEER_AUDIO_SEAT;
                if (usb::seat::active_login_epoch(caller) == display_grant)
                    delegated.flags |= TUNIX_SERVICE_PEER_AUDIO_REVIEW;
            }
        }
    }
    auto& scope = *static_cast<Scope*>(scope_file->context);
    if (!publisher_live(scope)) {
        vfs::put(scope_file);
        return -TU_ECONNREFUSED;
    }
    delegated.provider = scope.incarnation;
    Listener* listener = nullptr;
    {
        LockedIrq guard(scope.lock);
        listener = static_cast<Listener*>(scope.names.find(key, name, size_t(length)));
        if (listener)
            __atomic_add_fetch(&listener->references, 1u, __ATOMIC_RELAXED);
    }
    vfs::put(scope_file);
    if (!listener)
        return -TU_ENOENT;
    long result;
    for (;;) {
        {
            user::InterruptWait registration(listener->changed);
            const auto waited = listener->changed.wait(
                [](void* p) {
                    auto& listener = *static_cast<Listener*>(p);
                    LockedIrq guard(listener.lock);
                    return listener.closed || listener.count < listener.backlog;
                },
                listener, flags & TU_O_NONBLOCK ? 0 : UINT64_MAX, true);
            if (waited != thread::WaitResult::ready) {
                result = waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
                break;
            }
        }
        vfs::File* endpoints[2];
        result = create_transport(flags, listener->kind, endpoints);
        if (result)
            break;
        set_peer(*endpoints[0], listener->identity);
        set_login_peer(*endpoints[0], listener->login);
        const bool ordinary_account =
            !delegated.flags && listener->scope->role == service_image::Role::users;
        if (ordinary_account) {
            // Discovery can cross fork. An authenticated conversation cannot.
            // The server also checks these stamps at launch admission.
            delegated.incarnation = process.incarnation;
            delegated.image = __atomic_load_n(&process.image_epoch, __ATOMIC_ACQUIRE);
        }
        if (ordinary_account || delegated.flags ||
            listener->scope->role == service_image::Role::storage) {
            // Keep the accepted transport private. Storage snapshots these
            // immutable identities into a transferable leaf proof for user-srv;
            // the endpoint itself never enters the account-service FD graph.
            // A storage connection from the physical compositor also stamps
            // the current seat epoch. Never upgrade a pre-login or inherited
            // connection to a newly acquired seat.
            if (!delegated.flags && listener->scope->role == service_image::Role::storage) {
                display_grant = usb::seat::active_login_epoch(process);
                if (display_grant)
                    delegated.image = process.image_epoch;
            }
            set_service_peer(*endpoints[1], delegated, display_grant);
            if (ordinary_account || delegated.flags)
                bind_service_transport(*endpoints[0]);
            // A recording or output connection may be withdrawn with the
            // seat. Register both lifetimes together before publishing the
            // endpoint. Audio gets no display scope or render completion ABI.
            const bool render = delegated.flags == TUNIX_SERVICE_PEER_RENDER;
            if (render || delegated.flags == TUNIX_SERVICE_PEER_DISPLAY ||
                (delegated.flags & TUNIX_SERVICE_PEER_AUDIO)) {
                const auto bytes = render ? sizeof(tunix_render_completion) : 0;
                const auto binding = (delegated.flags & TUNIX_SERVICE_PEER_AUDIO_SEAT)
                                         ? SeatBinding::active_login
                                         : SeatBinding::scanout;
                if (!bind_live_transport(*endpoints[0], process, bytes, display_grant, binding)) {
                    vfs::put(endpoints[0]);
                    vfs::put(endpoints[1]);
                    result = -TU_ESTALE;
                    break;
                }
            } else if (ordinary_account || (delegated.flags & TUNIX_SERVICE_PEER_REMOTE_AUTH))
                bind_image_transport(*endpoints[0], delegated);
        }
        if (listener->scope->publisher) {
            bind_service_transport(*endpoints[1]);
        }

        // Endpoint 1 already authenticates the connecting process snapshot.
        struct Enqueue {
            Listener* listener;
            vfs::File* server;
            long result;
        } enqueue{listener, endpoints[1], -TU_EMFILE};

        const vfs::Descriptor entry{endpoints[0], TU_RIGHT_ALL};
        const auto installed = vfs::install_received(
            *process.files, &entry, 1, flags & TU_O_CLOEXEC,
            [](void* p, const int* descriptors, unsigned count) {
                auto& enqueue = *static_cast<Enqueue*>(p);
                if (!count)
                    return false;
                auto& listener = *enqueue.listener;
                LockedIrq guard(listener.lock);
                if (listener.closed) {
                    enqueue.result = -TU_ECONNREFUSED;
                    return false;
                }
                if (listener.count == listener.backlog) {
                    enqueue.result = -TU_EAGAIN;
                    return false;
                }
                *listener.tail = enqueue.server;
                listener.tail = &transport_pending_link(*enqueue.server);
                ++listener.count;
                enqueue.server = nullptr; // Pending queue takes the factory reference.
                enqueue.result = descriptors[0];
                return true;
            },
            &enqueue);
        vfs::put(endpoints[0]);
        vfs::put(enqueue.server);
        notify(*listener);
        result = installed == -TU_EFAULT || installed >= 0 ? enqueue.result : installed;
        if (result != -TU_EAGAIN || (flags & TU_O_NONBLOCK))
            break;
    }
    put(*listener);
    return result;
}

long service_accept(int descriptor, unsigned flags) {
    if (flags & ~(TU_O_NONBLOCK | TU_O_CLOEXEC))
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    vfs::File* file;
    const auto error = vfs::get(*process.files, descriptor, TU_RIGHT_READ, file);
    if (error)
        return error;
    if (file->operations != &listener_operations &&
        file->operations != &service_listener_operations) {
        vfs::put(file);
        return -TU_EINVAL;
    }
    auto& listener = *static_cast<Listener*>(file->context);
    if (!publisher_is(*listener.scope, process)) {
        vfs::put(file);
        return -TU_EPERM;
    }
    const bool nonblocking = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK;
    thread::WaitResult waited;
    {
        user::InterruptWait registration(listener.changed);
        waited = listener.changed.wait(
            [](void* p) {
                auto& listener = *static_cast<Listener*>(p);
                LockedIrq guard(listener.lock);
                if (listener.closed)
                    return true;
                if (!listener.count || listener.accepting)
                    return false;
                listener.accepting = true;
                return true;
            },
            &listener, nonblocking ? 0 : UINT64_MAX, true);
    }
    long result = waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
    if (waited == thread::WaitResult::ready) {
        vfs::File* endpoint = nullptr;
        {
            LockedIrq guard(listener.lock);
            if (!listener.closed)
                endpoint = listener.pending;
        }
        result = -TU_ECONNREFUSED;
        if (endpoint) {
            __atomic_store_n(&endpoint->flags, uint32_t(TU_O_RDWR | (flags & TU_O_NONBLOCK)),
                             __ATOMIC_RELEASE);
            result = vfs::install_reference(*process.files, *endpoint, flags & TU_O_CLOEXEC);
            {
                LockedIrq guard(listener.lock);
                if (result >= 0) {
                    auto& next = transport_pending_link(*endpoint);
                    listener.pending = next;
                    next = nullptr;
                    if (!listener.pending)
                        listener.tail = &listener.pending;
                    --listener.count;
                }
                listener.accepting = false;
            }
            if (result >= 0)
                vfs::put(endpoint);
        }
        notify(listener);
    }
    vfs::put(file);
    return result;
}
}
