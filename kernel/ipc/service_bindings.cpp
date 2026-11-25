#include <kernel/service_bindings.hpp>
#include <kernel/debug.hpp>
#include <kernel/clock.hpp>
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
    Binding old;
    {
        LockedIrq guard(index_lock_);
        old = b;
        b = {};
    }
    if (old.group)
        drop_group(old, detached);
    completions_.wake_all();
    if (old.charged)
        __atomic_sub_fetch(&old.files->service_bindings, 1u, __ATOMIC_RELEASE);
    vfs::put(old.file);
    vfs::release(old.files);
    if (old.client)
        user::release_space(*old.client);
    if (old.server)
        user::release_space(*old.server);
    if (old.physical && !old.group)
        memory::pages.release(old.physical, 3);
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
    for (auto& b : bindings_)
        if (b.control && b.identity == wait.identity && b.process == wait.process)
            return &b;
    return nullptr;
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
    for (auto& b : bindings_)
        if (b.control && (!incarnation || b.incarnation == incarnation))
            __atomic_store_n(&b.control->open, 0u, __ATOMIC_RELEASE);
}

void Pool::wake() {
    completions_.wake_all();
}

void Pool::withdraw_all() {
    for (auto& b : bindings_)
        if (b.client)
            drop(b);
}

void Pool::invalidate_matching(bool (*match)(const vfs::File&, const void*), const void* context) {
    {
        LockedIrq guard(index_lock_);
        for (auto& binding : bindings_)
            if (binding.control && binding.file && match(*binding.file, context))
                __atomic_store_n(&binding.control->open, 0u, __ATOMIC_RELEASE);
    }
    completions_.wake_all();
}

void Pool::withdraw_matching(bool (*matches)(const vfs::File&, const void*), const void* context) {
    for (auto& b : bindings_)
        if (b.client && b.file && matches(*b.file, context))
            drop(b);
}

void Pool::withdraw_process(user::Process& process) {
    for (auto& b : bindings_)
        if (b.process == &process)
            drop(b);
}

void Pool::withdraw_description(vfs::File& file) {
    for (auto& b : bindings_)
        if (b.file == &file)
            drop(b);
}

void Pool::retire_process(user::Process& process) {
    {
        LockedIrq guard(index_lock_);
        bool found = false;
        for (auto& b : bindings_)
            if (b.control && b.process == &process) {
                found = true;
                break;
            }
        if (!found)
            return;
    }
    // Callers either exclude enrollment with the image gate or have published
    // dying. An in-progress enrollment rechecks dying before opening its control.
    // Unrelated child retirement must not wait for a provider's active RPC.
    Guard guard(backend_);
    withdraw_process(process);
}

void Pool::retire_files(vfs::Files& files, int descriptor) {
    if (!__atomic_load_n(&files.service_bindings, __ATOMIC_ACQUIRE))
        return;
    {
        LockedIrq guard(index_lock_);
        bool found = false;
        for (auto& b : bindings_)
            if (b.control && b.files == &files && (descriptor < 0 || b.descriptor == descriptor)) {
                found = true;
                break;
            }
        if (!found)
            return;
    }
    // Files enrollment exclusion prevents a new matching binding here. Do not
    // enter unrelated provider gates merely because another backend is active.
    Guard guard(backend_);
    for (auto& b : bindings_)
        if (b.files == &files && (descriptor < 0 || b.descriptor == descriptor))
            drop(b);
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
    for (auto& b : bindings_) {
        if (b.process != &process || b.descriptor != int(descriptor))
            continue;
        if (!__atomic_load_n(&b.control->open, __ATOMIC_ACQUIRE)) {
            drop(b);
            continue;
        }
        if (!backend_.eligible(process, *b.file)) {
            drop(b);
            return -TU_ENOTSUP;
        }
        return export_to(process, output, backend_.interface, descriptor, b.identity,
                         b.client_address[0]);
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
    Binding* b = nullptr;
    for (auto& candidate : bindings_)
        if (!candidate.client) {
            b = &candidate;
            break;
        }
    if (!b && (backend_.group_lane || backend_.grow) && bindings_.size() < 2048) {
        auto* segment = decltype(bindings_)::prepare();
        if (!segment)
            return -TU_ENOMEM;
        // Backend authority excludes competing growers. Publish the fully
        // constructed segment under the index lock before readers can see it.
        {
            LockedIrq index(index_lock_);
            const auto first = bindings_.size();
            if (bindings_.publish(segment)) {
                b = &bindings_[first];
                segment = nullptr;
            }
        }
        decltype(bindings_)::discard(segment);
    }
    if (!b || !next_identity_)
        return -TU_EAGAIN;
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
        okay = lanes && lanes <= 16 && lane < lanes && prepare_group(*b, lanes, lane);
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
    if (!window.physical) return;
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
    window = {};
}

long Pool::window(user::Process& process, uint64_t identity, unsigned demand, bool transmit) {
    namespace rx = ::network::receive;
    static_assert(sizeof(tunix_service_control_page) <= control_stride);
    if (!backend_.attach_window || !demand) return -TU_ENOTSUP;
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
    if (window.physical) return transmit ? long(window.client[0] | window.pages) : 0;
    window.pages = rx::pages_for(demand);
    window.physical = memory::pages.allocate(window.pages + !transmit);
    if (!window.physical) return -TU_ENOMEM;
    auto* bytes = reinterpret_cast<uint8_t*>(memory::direct_base + window.physical);
    __builtin_memset(bytes, 0, (window.pages + !transmit) * rx::page);
    if (!transmit) reinterpret_cast<rx::Cursor*>(bytes)->position = rx::closed;
    for (unsigned i = 0; i < (transmit ? 1u : 2u); ++i) {
        const auto physical = window.physical + i * rx::page;
        const auto size = (transmit || i ? window.pages : 1) * rx::page;
        auto map = [&](user::Space& space, uintptr_t& address, bool writable) {
            address = user::reserve_service_mapping(space, physical, size, b);
            return address && user::prepare_service_mapping_close(space, address, b) &&
                   user::activate_service_mapping(space, address, b,
                       user::read | (writable ? unsigned(user::write) : 0u));
        };
        if (!map(*b->client, window.client[i], !i) || !map(*b->server, window.server[i], !transmit)) {
            drop_window(*b, window, true, transmit);
            return -TU_ENOMEM;
        }
    }
    const long result = backend_.attach_window(*b->file, identity, window.server[0],
                                                window.server[1], window.pages, transmit);
    if (result) {
        // A lost reply may have exposed provider pointers. Ordinary binding
        // detach coordinates their lifetime, retaining inert aliases on doubt.
        if (result != -TU_EBUSY) drop(*b);
        else drop_window(*b, window, true, transmit);
        return result;
    }
    window.exposed = true;
    if (transmit) return long(window.client[0] | window.pages);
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
