#include <kernel/ipc.hpp>
#include <kernel/cap_profile.hpp>
#include <kernel/heap.hpp>
#include "../proc/user_internal.hpp"
#include <new>
#include <tunix/service.h>

namespace kernel::ipc {
namespace {
constexpr unsigned names = 16, maximum_pending = 16;

struct Budget {
    uint32_t uid = 0;
    unsigned scopes = 0, listeners = 0;
};

SpinLock budget_lock;
Budget budgets[64];
unsigned scope_count, listener_count;
// Each controlled instance has a publication and one named listener. Reserve
// another generation per role while supervised directories still pin old scopes.
struct ControlledUsage { unsigned scopes, listeners; };
ControlledUsage controlled[service_image::role_count + 1]{};

bool charge(uint32_t uid, bool scope, service_image::Role role = service_image::Role::none) {
    LockedIrq guard(budget_lock);
    if (role != service_image::Role::none) {
        auto& usage = controlled[unsigned(role)];
        auto& used = scope ? usage.scopes : usage.listeners;
        if (used >= 2 * service_policy::lookup(role)->instances)
            return false;
        ++used;
        return true;
    }
    auto& total = scope ? scope_count : listener_count;
    if (total == (scope ? 16u : 64u))
        return false;
    Budget* empty = nullptr;
    for (auto& budget : budgets) {
        if ((budget.scopes || budget.listeners) && budget.uid == uid) {
            auto& count = scope ? budget.scopes : budget.listeners;
            if (count == (scope ? 4u : 16u))
                return false;
            ++count;
            ++total;
            return true;
        }
        if (!budget.scopes && !budget.listeners)
            empty = &budget;
    }
    if (!empty)
        return false;
    *empty = {uid, scope ? 1u : 0u, scope ? 0u : 1u};
    ++total;
    return true;
}

void uncharge(uint32_t uid, bool scope, service_image::Role role = service_image::Role::none) {
    LockedIrq guard(budget_lock);
    if (role != service_image::Role::none) {
        auto& usage = controlled[unsigned(role)];
        auto& used = scope ? usage.scopes : usage.listeners;
        if (!used)
            debug::panic("ipc", "missing supervised charge");
        --used;
        return;
    }
    for (auto& budget : budgets)
        if ((budget.scopes || budget.listeners) && budget.uid == uid) {
            --(scope ? budget.scopes : budget.listeners);
            --(scope ? scope_count : listener_count);
            return;
        }
    debug::panic("ipc", "missing service charge");
}

struct Listener;

struct Scope {
    unsigned references = 1;
    uint32_t uid;
    SpinLock lock;
    Listener* entries[names]{}; // Weak references, protected through removal.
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

struct Directory {
    SpinLock lock;
    vfs::File* current = nullptr;
    int32_t supervisor;
    uint64_t incarnation, image;
    service_instance::DeviceIdentity device{}; // Immutable supervised hardware binding.
    int32_t recipient = 0;
    service_image::Role recipient_role = service_image::Role::none;
    uint64_t recipient_incarnation = 0, recipient_image = 0;
};

void release_directory(vfs::File& file) {
    auto* directory = static_cast<Directory*>(file.context);
    vfs::put(directory->current);
    directory->~Directory();
    memory::deallocate(directory);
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

struct Listener {
    unsigned references = 1;
    Scope* scope;
    uint32_t uid;
    char name[64]{};
    tunix_ucred identity;
    tunix_login_peer login;
    TransportKind kind;
    SpinLock lock;
    bool closed = false, accepting = false;
    unsigned head = 0, count = 0, backlog;
    vfs::File* pending[maximum_pending]{};
    thread::WaitQueue changed;
    PollSource events;
};

void put(Scope& scope) {
    if (!__atomic_sub_fetch(&scope.references, 1u, __ATOMIC_ACQ_REL)) {
        uncharge(scope.uid, true, scope.role);
        memory::deallocate(&scope);
    }
}

void put(Listener& listener) {
    if (!__atomic_sub_fetch(&listener.references, 1u, __ATOMIC_ACQ_REL)) {
        uncharge(listener.uid, false, listener.scope->role);
        put(*listener.scope);
        memory::deallocate(&listener);
    }
}

void notify(Listener& listener) {
    listener.changed.wake_all();
    listener.events.notify();
}

bool equal(const char* a, const char* b) {
    for (unsigned i = 0; i < 64; ++i) {
        if (a[i] != b[i])
            return false;
        if (!a[i])
            return true;
    }
    return false;
}

long name_from(uintptr_t address, char (&name)[64]) {
    auto& space = *user::current_task()->process->space;
    for (unsigned i = 0; i < sizeof(name); ++i) {
        if (address > UINTPTR_MAX - i || !user::copy_from(space, &name[i], address + i, 1))
            return -TU_EFAULT;
        if (!name[i])
            return i ? 0 : -TU_EINVAL;
        if (name[i] == '/')
            return -TU_EINVAL;
    }
    return -TU_ENAMETOOLONG;
}

void release_scope(vfs::File& file) {
    put(*static_cast<Scope*>(file.context));
}

void release_listener(vfs::File& file) {
    auto& listener = *static_cast<Listener*>(file.context);
    // Remove the weak name before dropping the listener's base reference.
    {
        LockedIrq guard(listener.scope->lock);
        for (auto& entry : listener.scope->entries)
            if (entry == &listener)
                entry = nullptr;
    }
    vfs::File* pending[maximum_pending];
    unsigned count;
    {
        LockedIrq guard(listener.lock);
        listener.closed = true;
        count = listener.count;
        for (unsigned i = 0; i < count; ++i)
            pending[i] = listener.pending[(listener.head + i) % maximum_pending];
        listener.count = 0;
    }
    notify(listener);
    for (unsigned i = 0; i < count; ++i)
        vfs::put(pending[i]);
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
                                           nullptr, nullptr, nullptr, false, false, nullptr, true};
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

long get_scope(int descriptor, uint64_t rights, vfs::File*& file,
               tunix_service_peer* delegated = nullptr) {
    if (delegated) *delegated = {};
    auto error = vfs::get(*user::current_task()->process->files, descriptor, rights, file);
    if (error)
        return error;
    if (file->operations == &directory_operations || file->operations == &delegation_operations) {
        auto& directory = *static_cast<Directory*>(file->context);
        if (file->operations == &delegation_operations) {
            auto& recipient = *user::current_task()->process;
            if (rights != TU_RIGHT_LOOKUP || directory.recipient != recipient.pid ||
                directory.recipient_incarnation != recipient.incarnation ||
                directory.recipient_image != __atomic_load_n(&recipient.image_epoch, __ATOMIC_ACQUIRE) ||
                user::active_service_role(recipient) != directory.recipient_role) {
                vfs::put(file); file = nullptr;
                return -TU_EPERM;
            }
            if (delegated)
                *delegated = {uint32_t(directory.recipient_role), TUNIX_SERVICE_PEER_DELEGATED,
                              recipient.incarnation, directory.recipient_image, 0};
        }
        auto* current = current_scope(directory);
        auto& caller = *user::current_task()->process;
        if (delegated && !delegated->flags && directory.supervisor == caller.pid &&
            directory.incarnation == caller.incarnation &&
            directory.image == __atomic_load_n(&caller.image_epoch, __ATOMIC_ACQUIRE) &&
            user::active_service_role(caller) == service_image::Role::init &&
            (static_cast<Scope*>(current->context)->role == service_image::Role::network ||
             static_cast<Scope*>(current->context)->role == service_image::Role::users ||
             static_cast<Scope*>(current->context)->role == service_image::Role::storage))
            *delegated = {TU_ROLE_INIT, TUNIX_SERVICE_PEER_SUPERVISOR,
                          caller.incarnation, directory.image, 0};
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
    if (!charge(uid, true, role)) {
        return -TU_ENFILE;
    }
    auto* storage = memory::allocate(sizeof(Scope), alignof(Scope));
    if (!storage) {
        uncharge(uid, true, role);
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
    auto* directory_storage = memory::allocate(sizeof(Directory), alignof(Directory));
    auto* file =
        directory_storage ? make_file(directory_operations, directory_storage, 0) : nullptr;
    if (!file) {
        memory::deallocate(directory_storage);
        vfs::put(connection);
        vfs::put(publication);
        publication = connection = nullptr;
        return -TU_ENOMEM;
    }
    auto& supervisor = *user::current_task()->process;
    auto* directory = new (directory_storage) Directory{};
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
    if (device) *device = {};
    auto& caller = *user::current_task()->process;
    if (user::active_service_role(caller) != service_image::Role::init ||
        user::active_service_role(recipient) != recipient_role)
        return -TU_EPERM;
    vfs::File* source = nullptr;
    if (auto error = vfs::get(*caller.files, descriptor, TU_RIGHT_LOOKUP, source))
        return error;
    if (source->operations != &directory_operations) {
        vfs::put(source);
        return -TU_EPERM;
    }
    auto& original = *static_cast<Directory*>(source->context);
    if (original.supervisor != caller.pid || original.incarnation != caller.incarnation ||
        original.image != caller.image_epoch ||
        (provider_role == service_image::Role::nic_driver ? !original.device.valid() : !original.device.empty())) {
        vfs::put(source);
        return -TU_EPERM;
    }
    auto* snapshot = current_scope(original);
    auto& scope = *static_cast<Scope*>(snapshot->context);
    if (scope.role != provider_role || !publisher_live(scope)) {
        vfs::put(snapshot); vfs::put(source);
        return -TU_ECONNREFUSED;
    }
    auto* storage = memory::allocate(sizeof(Directory), alignof(Directory));
    auto* file = storage ? make_file(delegation_operations, storage, 0) : nullptr;
    if (!file) {
        memory::deallocate(storage); vfs::put(snapshot); vfs::put(source);
        return -TU_ENOMEM;
    }
    auto* directory = new (storage) Directory{};
    directory->current = snapshot;
    directory->device = original.device;
    if (device) *device = original.device;
    directory->recipient = recipient.pid;
    directory->recipient_role = recipient_role;
    directory->recipient_incarnation = recipient.incarnation;
    directory->recipient_image = recipient.image_epoch;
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
            if (process) user::put(*process);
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

long service_scope(unsigned flags) {
    if (flags & ~TU_O_CLOEXEC)
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    const auto uid = user::credentials(process).user.real;
    if (!charge(uid, true))
        return -TU_ENFILE;
    auto* storage = memory::allocate(sizeof(Scope), alignof(Scope));
    if (!storage) {
        uncharge(uid, true);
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
    if ((type != TU_SOCK_STREAM && type != TU_SOCK_SEQPACKET) || !backlog ||
        backlog > maximum_pending)
        return -TU_EINVAL;
    char name[64];
    auto error = name_from(address, name);
    if (error)
        return error;
    vfs::File* scope_file;
    error = get_scope(descriptor, TU_RIGHT_WRITE, scope_file);
    if (error)
        return error;
    auto& scope = *static_cast<Scope*>(scope_file->context);
    if (scope.publisher && !equal(name, scope.endpoint)) {
        vfs::put(scope_file);
        return -TU_EPERM; // The compiled private launch endpoint, not a global name grant.
    }
    auto& process = *user::current_task()->process;
    const auto credentials = user::credentials(process);
    const auto uid = credentials.user.real;
    if (!charge(uid, false, scope.role)) {
        vfs::put(scope_file);
        return -TU_ENFILE;
    }
    auto* storage = memory::allocate(sizeof(Listener), alignof(Listener));
    if (!storage) {
        uncharge(uid, false, scope.role);
        vfs::put(scope_file);
        return -TU_ENOMEM;
    }
    auto& listener = *new (storage) Listener{};
    listener.scope = &scope;
    __atomic_add_fetch(&scope.references, 1u, __ATOMIC_RELAXED);
    listener.uid = uid;
    user::login_peer_snapshot(process, listener.login);
    listener.identity = {int32_t(process.pid), listener.login.uid,
                         listener.login.gid};
    listener.kind = type == TU_SOCK_STREAM ? TransportKind::stream : TransportKind::packet;
    listener.backlog = backlog;
    for (unsigned i = 0; (listener.name[i] = name[i]); ++i) {
    }
    auto* file = make_file(scope.publisher ? service_listener_operations : listener_operations,
                           &listener, flags);
    if (!file) {
        put(listener);
        vfs::put(scope_file);
        return -TU_ENOMEM;
    }

    struct Publish {
        Listener* listener;
        long result;
    } publish{&listener, -TU_EMFILE};

    const vfs::Descriptor entry{file, TU_RIGHT_ALL};
    const auto installed = vfs::install_received(
        *process.files, &entry, 1, flags & TU_O_CLOEXEC,
        [](void* p, const int* descriptors, unsigned count) {
            auto& publish = *static_cast<Publish*>(p);
            if (!count)
                return false;
            auto& listener = *publish.listener;
            LockedIrq guard(listener.scope->lock);
            Listener** free = nullptr;
            for (auto& entry : listener.scope->entries) {
                if (entry && equal(entry->name, listener.name)) {
                    publish.result = -TU_EADDRINUSE;
                    return false;
                }
                if (!entry && !free)
                    free = &entry;
            }
            if (!free) {
                publish.result = -TU_ENOSPC;
                return false;
            }
            *free = &listener;
            publish.result = descriptors[0];
            return true;
        },
        &publish);
    if (installed >= 0 && publish.result >= 0 && scope.role == service_image::Role::users) {
        vfs::File* previous;
        {
            LockedIrq guard(account_lock);
            previous = account_scope;
            __atomic_add_fetch(&scope_file->references, 1u, __ATOMIC_RELAXED);
            account_scope = scope_file;
        }
        vfs::put(previous);
    }
    vfs::put(file);
    vfs::put(scope_file);
    return installed == -TU_EFAULT || installed >= 0 ? publish.result : installed;
}

uint64_t account_incarnation() {
    LockedIrq guard(account_lock);
    return account_scope ? static_cast<Scope*>(account_scope->context)->incarnation : 0;
}

void retire_account_scope(user::Process& p) {
    vfs::File* retired = nullptr;
    {
        LockedIrq guard(account_lock);
        if (account_scope && static_cast<Scope*>(account_scope->context)->incarnation == p.incarnation) {
            retired = account_scope;
            account_scope = nullptr;
        }
    }
    vfs::put(retired);
}

long service_connect(int descriptor, uintptr_t address, unsigned flags) {
    if (flags & ~(TU_O_NONBLOCK | TU_O_CLOEXEC))
        return -TU_EINVAL;
    char name[64];
    auto error = name_from(address, name);
    if (error)
        return error;
    vfs::File* scope_file;
    tunix_service_peer delegated{};
    if (descriptor == TU_CAP_PROFILE_SCOPE) {
        auto& caller = *user::current_task()->process;
        auto* grant = caller.space->cap_generation;
        if (!grant || !(grant->spec.service_flags & TU_CAP_REMOTE_AUTH) ||
            !grant->admits(user::credentials(caller).user.effective))
            return -TU_EPERM;
        LockedIrq guard(account_lock);
        if (!account_scope || static_cast<Scope*>(account_scope->context)->incarnation != caller.space->cap_accounts)
            return -TU_ECONNREFUSED;
        scope_file = account_scope;
        __atomic_add_fetch(&scope_file->references, 1u, __ATOMIC_RELAXED);
        const unsigned peer_flags = TUNIX_SERVICE_PEER_REMOTE_AUTH |
            ((grant->spec.service_flags & TU_CAP_SESSION_MONITOR) ? TUNIX_SERVICE_PEER_SESSION_MONITOR : 0u);
        delegated = {0, peer_flags, caller.incarnation, caller.image_epoch, 0};
    } else
        error = get_scope(descriptor, TU_RIGHT_LOOKUP, scope_file, &delegated);
    if (error)
        return error;
    // A delegated connection cannot wait on provider backlog while holding the
    // image gate. Explicit nonblocking setup permits bounded caller retries.
    struct ImagePin {
        user::Process* process = nullptr;
        ~ImagePin() { if (process) process->image_lock.unlock(); }
    } image;
    if (delegated.flags) {
        if (!(flags & TU_O_NONBLOCK)) { vfs::put(scope_file); return -TU_EINVAL; }
        auto& caller = *user::current_task()->process;
        caller.image_lock.lock();
        image.process = &caller;
        if (__atomic_load_n(&caller.dying, __ATOMIC_ACQUIRE) ||
            caller.image_epoch != delegated.image ||
            uint32_t(user::active_service_role(caller)) != delegated.role) {
            vfs::put(scope_file); return -TU_EPERM;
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
        for (auto* entry : scope.entries)
            if (entry && equal(entry->name, name)) {
                listener = entry;
                __atomic_add_fetch(&listener->references, 1u, __ATOMIC_RELAXED);
                break;
            }
    }
    vfs::put(scope_file);
    if (!listener)
        return -TU_ENOENT;
    auto& process = *user::current_task()->process;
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
        if (delegated.flags || scope.role == service_image::Role::storage) {
            // Keep the accepted transport private. Storage snapshots these
            // immutable identities into a transferable leaf proof for user-srv;
            // the endpoint itself never enters the account-service FD graph.
            set_service_peer(*endpoints[1], delegated);
            if (delegated.flags)
                bind_service_transport(*endpoints[0]);
            if (delegated.flags & TUNIX_SERVICE_PEER_REMOTE_AUTH)
                bind_profile_transport(*endpoints[0], delegated.incarnation, delegated.image);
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
                listener.pending[(listener.head + listener.count) % maximum_pending] =
                    enqueue.server;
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
                endpoint = listener.pending[listener.head];
        }
        result = -TU_ECONNREFUSED;
        if (endpoint) {
            __atomic_store_n(&endpoint->flags, uint32_t(TU_O_RDWR | (flags & TU_O_NONBLOCK)),
                             __ATOMIC_RELEASE);
            result = vfs::install_reference(*process.files, *endpoint, flags & TU_O_CLOEXEC);
            {
                LockedIrq guard(listener.lock);
                if (result >= 0) {
                    listener.pending[listener.head] = nullptr;
                    listener.head = (listener.head + 1) % maximum_pending;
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
