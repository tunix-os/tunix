#include <kernel/terminal_direct.hpp>
#include <kernel/terminal.hpp>
#include <kernel/terminal_service.hpp>
#include <kernel/service_image.hpp>
#include <kernel/debug.hpp>
#include <kernel/clock.hpp>
#include <tunix/terminal_direct.h>
#include "../proc/user_internal.hpp"

namespace kernel::terminal::direct {
namespace {
constexpr unsigned capacity = 32;

struct Binding {
    uint64_t identity = 0, incarnation = 0, physical = 0;
    user::Process* process = nullptr; // Removed before process destruction.
    user::Space *client = nullptr, *server = nullptr;
    vfs::Files* files = nullptr;
    vfs::File* file = nullptr;
    int descriptor = -1;
    uintptr_t client_address[3]{}, server_address[3]{};
    tunix_terminal_control_page* control = nullptr;
    bool attached = false, exposed = false, charged = false;
};

constinit Binding bindings[capacity];
SpinLock index_lock;
thread::WaitQueue completions;
uint64_t next_identity = 2; // Authority gate; never wrap/reuse identities.

tunix_terminal_response_page* response(const Binding& b) {
    return reinterpret_cast<tunix_terminal_response_page*>(memory::direct_base + b.physical + 8192);
}

void drop(Binding& b) {
    {
        LockedIrq guard(index_lock);
        if (b.control)
            __atomic_store_n(&b.control->open, 0u, __ATOMIC_RELEASE);
    }
    // The worker removes the attachment before replying. On owner failure,
    // removing its aliases still fences all accesses before backing is reused.
    if (b.attached) {
        tunix_terminal_message message{};
        message.operation = TU_TERMINAL_DETACH;
        message.token = b.identity;
        service::call(message, b.incarnation);
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (b.server_address[i] && !user::revoke_terminal(*b.server, b.server_address[i], &b))
            debug::panic("tty-direct", "lost service mapping");
        if (b.client_address[i]) {
            const bool retired = b.exposed
                                     ? user::close_terminal(*b.client, b.client_address[i], &b)
                                     : user::revoke_terminal(*b.client, b.client_address[i], &b);
            if (!retired)
                debug::panic("tty-direct", "lost prepared client mapping");
        }
    }
    Binding old;
    {
        LockedIrq guard(index_lock);
        old = b;
        b = {};
    }
    completions.wake_all();
    if (old.charged)
        __atomic_sub_fetch(&old.files->terminal_bindings, 1u, __ATOMIC_RELEASE);
    vfs::put(old.file);
    vfs::release(old.files);
    if (old.client)
        user::release_space(*old.client);
    if (old.server)
        user::release_space(*old.server);
    if (old.physical)
        memory::pages.release(old.physical, 3);
}

struct Enrollment {
    vfs::Files& files;

    explicit Enrollment(vfs::Files& f) : files(f) {
        if (!files.enrollment_gate.lock())
            debug::panic("tty-direct", "enrollment outside thread context");
    }

    ~Enrollment() {
        files.enrollment_gate.unlock();
    }
};

struct Wait {
    user::Process* process;
    uint64_t identity;
    uint32_t sequence;
};

Binding* find(const Wait& wait) {
    for (auto& b : bindings)
        if (b.control && b.identity == wait.identity && b.process == wait.process)
            return &b;
    return nullptr;
}

bool complete(void* pointer) {
    auto& wait = *static_cast<Wait*>(pointer);
    LockedIrq guard(index_lock);
    auto* b = find(wait);
    return !b || !__atomic_load_n(&b->control->open, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&response(*b)->sequence, __ATOMIC_ACQUIRE) >= wait.sequence;
}
}

void disconnected() {
    LockedIrq guard(index_lock);
    for (auto& b : bindings)
        if (b.control)
            __atomic_store_n(&b.control->open, 0u, __ATOMIC_RELEASE);
}

void wake() {
    completions.wake_all();
}

void withdraw_all() {
    for (auto& b : bindings)
        if (b.client)
            drop(b);
}

void withdraw_process(user::Process& process) {
    for (auto& b : bindings)
        if (b.process == &process)
            drop(b);
}

void withdraw_description(vfs::File& file) {
    for (auto& b : bindings)
        if (b.file == &file)
            drop(b);
}

void retire_process(user::Process& process) {
    Transition transition(false);
    withdraw_process(process);
}

void retire_files(vfs::Files& files, int descriptor) {
    if (!__atomic_load_n(&files.terminal_bindings, __ATOMIC_ACQUIRE))
        return;
    Transition transition(false);
    for (auto& b : bindings)
        if (b.files == &files && (descriptor < 0 || b.descriptor == descriptor))
            drop(b);
}

FilesChange::FilesChange(vfs::Files& files, int descriptor) : files_(files) {
    if (!files_.enrollment_gate.lock())
        debug::panic("tty-direct", "descriptor mutation outside thread context");
    retire_files(files_, descriptor);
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

long enroll(user::Process& process, unsigned descriptor, uintptr_t output) {
    if (descriptor >= vfs::max_descriptors)
        return -TU_EBADF;
    Enrollment enrollment(*process.files);
    Transition transition(false);
    if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE) || !direct_allowed() ||
        __atomic_load_n(&process.space->process_owners, __ATOMIC_ACQUIRE) != 1 ||
        __atomic_load_n(&process.files->process_owners, __ATOMIC_ACQUIRE) != 1)
        return -TU_ENOTSUP;
    for (auto& b : bindings) {
        if (b.process != &process || b.descriptor != int(descriptor))
            continue;
        if (!__atomic_load_n(&b.control->open, __ATOMIC_ACQUIRE)) {
            drop(b);
            continue;
        }
        tunix_terminal_message result{};
        result.id = b.identity;
        result.token = b.client_address[0];
        return user::copy_to(*process.space, output, &result, sizeof(result)) ? 0 : -TU_EFAULT;
    }
    vfs::File* file = nullptr;
    const auto error = vfs::get(*process.files, descriptor, 0, file);
    if (error)
        return error;
    uint64_t descriptor_rights = 0;
    const auto flags = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE);
    vfs::rights_get(*process.files, descriptor, descriptor_rights);
    unsigned rights = 0;
    if ((flags & TU_O_ACCMODE) != TU_O_WRONLY && (descriptor_rights & TU_RIGHT_READ))
        rights |= TU_RIGHT_READ;
    if ((flags & TU_O_ACCMODE) != TU_O_RDONLY && (descriptor_rights & TU_RIGHT_WRITE))
        rights |= TU_RIGHT_WRITE;
    if (!vfs::terminal_file(*file) || !rights) {
        vfs::put(file);
        return -TU_ENOTSUP;
    }
    Binding* b = nullptr;
    for (auto& candidate : bindings)
        if (!candidate.client) {
            b = &candidate;
            break;
        }
    if (!b || !next_identity) {
        vfs::put(file);
        return -TU_EAGAIN;
    }
    b->identity = next_identity++;
    b->file = file;
    b->files = process.files;
    vfs::retain(*b->files);
    b->client = process.space;
    user::retain_space(*b->client);
    b->process = &process;
    b->descriptor = int(descriptor);
    b->server = service::pin_owner(b->incarnation);
    b->physical = memory::pages.allocate(3);
    long result = -TU_ENOMEM;
    if (b->server && b->physical) {
        auto* bytes = reinterpret_cast<uint8_t*>(memory::direct_base + b->physical);
        for (unsigned i = 0; i < 3 * 4096; ++i)
            bytes[i] = 0;
        bool okay = true;
        for (unsigned i = 0; i < 3 && okay; ++i) {
            b->client_address[i] =
                user::reserve_terminal(*b->client, b->physical + i * 4096, 4096, b);
            b->server_address[i] =
                user::reserve_terminal(*b->server, b->physical + i * 4096, 4096, b);
            okay = b->client_address[i] && b->server_address[i] &&
                   user::prepare_terminal_close(*b->client, b->client_address[i], b) &&
                   user::activate_terminal(*b->client, b->client_address[i], b,
                                           user::read | (i == 1 ? unsigned(user::write) : 0u)) &&
                   user::activate_terminal(*b->server, b->server_address[i], b,
                                           user::read | (i == 2 ? unsigned(user::write) : 0u));
        }
        if (okay) {
            auto* control = reinterpret_cast<tunix_terminal_control_page*>(bytes);
            control->identity = b->identity;
            control->request_address = b->client_address[1];
            control->response_address = b->client_address[2];
            control->descriptor = descriptor;
            control->rights = rights;
            control->flags = flags;
            {
                LockedIrq guard(index_lock);
                b->control = control;
            }
            tunix_terminal_message attach{};
            attach.operation = TU_TERMINAL_ATTACH;
            attach.token = b->identity;
            const tunix_terminal_attachment addresses{b->server_address[0], b->server_address[1],
                                                      b->server_address[2]};
            __builtin_memcpy(attach.data, &addresses, sizeof(addresses));
            attach.size = sizeof(addresses);
            // A failed reply is uncertain: always attempt withdrawal before freeing aliases.
            b->attached = true;
            result = service::call(attach, b->incarnation);
            if (!result && !__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE)) {
                tunix_terminal_message exported{};
                exported.id = b->identity;
                exported.token = b->client_address[0];
                b->exposed = true; // Even a partial failed copyout may reveal the address.
                result = user::copy_to(*process.space, output, &exported, sizeof(exported))
                             ? 0
                             : -TU_EFAULT;
                if (!result && service::activate_direct(b->incarnation, &control->open)) {
                    b->charged = true;
                    __atomic_add_fetch(&b->files->terminal_bindings, 1u, __ATOMIC_RELEASE);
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

long control(unsigned operation, uintptr_t buffer) {
    auto* task = user::current_task();
    if (!task)
        return -TU_EPERM;
    tunix_terminal_message message{};
    if (!user::copy_from(*task->process->space, &message, buffer, sizeof(message)))
        return -TU_EFAULT;
    if (operation == TU_TERMINAL_ENROLL)
        return enroll(*task->process, message.argument, buffer);
    if (operation == TU_TERMINAL_WAKE) {
        if (user::active_service_role(*task->process) != service_image::Role::terminal)
            return -TU_EPERM;
        completions.wake_all();
        return 0;
    }
    Wait wait{task->process, message.token, message.argument};
    {
        LockedIrq guard(index_lock);
        auto* b = find(wait);
        if (!b || !__atomic_load_n(&b->control->open, __ATOMIC_ACQUIRE))
            return -TU_EIO;
        if (operation == TU_TERMINAL_WAIT) {
            if (!wait.sequence)
                return -TU_EINVAL;
            __atomic_store_n(&b->control->waiter, 1u, __ATOMIC_RELEASE);
        } else if (operation != TU_TERMINAL_KICK)
            return -TU_EINVAL;
    }
    service::kick_direct();
    if (operation == TU_TERMINAL_KICK)
        return 0;
    const auto status = completions.wait(complete, &wait, clock::now() + 5000000000ull);
    LockedIrq guard(index_lock);
    auto* b = find(wait);
    if (!b)
        return -TU_EIO;
    __atomic_store_n(&b->control->waiter, 0u, __ATOMIC_RELEASE);
    return status == thread::WaitResult::ready &&
                   __atomic_load_n(&b->control->open, __ATOMIC_ACQUIRE) &&
                   __atomic_load_n(&response(*b)->sequence, __ATOMIC_ACQUIRE) == wait.sequence
               ? 0
               : -TU_EIO;
}
}
