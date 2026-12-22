// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/stream_service.hpp>
#include <kernel/service_image.hpp>
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/ipc.hpp>
#include <kernel/object_index.hpp>
#include <tunix/stream_service.h>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::stream_service {
namespace {
/** One caller-owned copied request. Publication in the FIFO/index keeps
 * the stack record live until a reply or incarnation retirement completes.
 */
struct Request {
    ObjectNode index;
    thread::WaitQueue completion;
    tunix_stream_message message{};
    Request *previous = nullptr, *next = nullptr, *queue_next = nullptr;
    uint64_t incarnation = 0;
    bool fetched = false, done = false;
};

ObjectIndex requests;
Request *active = nullptr, *first = nullptr, *last = nullptr;
SpinLock lock;
thread::Mutex authority;
thread::WaitQueue events, completions;
ipc::PollSource poll;
user::Process* owner = nullptr; // Cleared by role revocation before process destruction.
uint64_t incarnation = 0, next_id = 1, last_owner = 0;
bool connected = false, readable = false, writable = false, kicked = false, copying = false;

uint64_t generation(const vfs::File& file) {
    return reinterpret_cast<uintptr_t>(file.context);
}

void notify() {
    events.wake_all();
    completions.wake_all();
    bindings.wake();
    poll.notify();
}

Request* disconnect_locked() {
    bindings.disconnected();
    connected = readable = writable = false;
    owner = nullptr;
    first = last = nullptr;
    auto* retired = active;
    active = nullptr;
    return retired;
}

void finish(Request& request) {
    if (!requests.remove(request.index))
        debug::panic("stream", "lost copied request identity");
    __atomic_store_n(&request.done, true, __ATOMIC_RELEASE);
    request.completion.wake_one();
}

void retire_requests(Request* retired) {
    for (auto* request = retired; request;) {
        auto* next = request->next;
        {
            LockedIrq guard(lock);
            request->message.result = -TU_EIO;
            finish(*request);
        }
        request = next;
    }
    notify();
}

bool completed(void* pointer) {
    return __atomic_load_n(&static_cast<Request*>(pointer)->done, __ATOMIC_ACQUIRE);
}

long call(tunix_stream_message& message, uint64_t expected) {
    Request request;
    const auto deadline = clock::now() + 5000000000ull;
    {
        LockedIrq guard(lock);
        if (!connected || expected != incarnation)
            return -TU_EIO;
        if (!next_id)
            return -TU_EOVERFLOW;
        request.message = message;
        request.message.id = next_id++;
        request.incarnation = expected;
        if (!requests.insert(request.index, request.message.id, &request))
            debug::panic("stream", "duplicate copied request identity");

        request.next = active;
        if (active)
            active->previous = &request;
        active = &request;
        if (last)
            last->queue_next = &request;
        else
            first = &request;
        last = &request;
    }
    events.wake_one();
    if (request.completion.wait(completed, &request, deadline) != thread::WaitResult::ready) {
        Request* retired = nullptr;
        {
            LockedIrq guard(lock);
            if (!request.done && connected && expected == incarnation)
                retired = disconnect_locked(); // Unknown outcome closes the provider incarnation.
        }
        if (retired)
            retire_requests(retired);
        // Another thread may own retirement. The stack record must remain
        // valid through its final wake regardless of which caller timed out.
        request.completion.wait(completed, &request);
    }
    LockedIrq guard(lock);
    message = request.message;
    return message.result;
}

unsigned ready(vfs::File& file) {
    LockedIrq guard(lock);
    if (!connected || generation(file) != incarnation)
        return TU_POLLERR | TU_POLLHUP;
    return (readable ? unsigned(TU_POLLIN) : 0u) | (writable ? unsigned(TU_POLLOUT) : 0u);
}

struct Readiness {
    uint64_t generation;
    bool writing;
};

bool available(void* pointer) {
    const auto& state = *static_cast<Readiness*>(pointer);
    LockedIrq guard(lock);
    return !connected || state.generation != incarnation || (state.writing ? writable : readable);
}

long await(vfs::File& file, bool writing) {
    if (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK)
        return -TU_EAGAIN;
    Readiness state{generation(file), writing};
    user::InterruptWait registration(completions);
    return completions.wait(available, &state, UINT64_MAX, true) == thread::WaitResult::interrupted
               ? -TU_EINTR
               : 0;
}

// Only one mediated reader owns the service's reserved owner ID 1. Direct
// clients use their pool identities (starting at 2). This is an operation lease,
// not a table/position lock, and the worker never needs it to process requests.
struct Reader {
    bool held = false;

    ~Reader() {
        if (!held)
            return;
        {
            LockedIrq guard(lock);
            copying = false;
        }
        completions.wake_all();
    }
};

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    Reader reader;
    const auto acquire = [](void*) {
        LockedIrq guard(lock);
        if (copying)
            return false;
        copying = true;
        return true;
    };
    {
        user::InterruptWait registration(completions);
        const auto waited = completions.wait(
            acquire, nullptr,
            (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK) ? 0 : UINT64_MAX,
            true);
        if (waited != thread::WaitResult::ready)
            return waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
    }
    reader.held = true;
    for (;;) {
        tunix_stream_message message{};
        message.operation = TU_STREAM_READ;
        message.size = bytes < TU_STREAM_TRANSFER ? bytes : unsigned(TU_STREAM_TRANSFER);
        const auto result = call(message, generation(file));
        if (result == -TU_EAGAIN) {
            const auto waited = await(file, false);
            if (waited)
                return waited;
            continue;
        }
        if (result < 0)
            return result >= -4095 ? result : -TU_EIO;
        if (!message.token || !result || uint64_t(result) > bytes || result > TU_STREAM_TRANSFER ||
            message.size != uint64_t(result))
            return -TU_EIO;
        const bool copied = transfer.out(transfer.context, 0, message.data, size_t(result));
        message.operation = TU_STREAM_ACK;
        message.argument = copied;
        message.size = 0;
        const auto ack = call(message, generation(file));
        return copied ? result : (ack ? -TU_EIO : -TU_EFAULT);
    }
}

long write(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    tunix_stream_message input{};
    input.operation = TU_STREAM_WRITE;
    input.size = bytes < TU_STREAM_TRANSFER ? bytes : unsigned(TU_STREAM_TRANSFER);
    if (!transfer.in(transfer.context, 0, input.data, input.size))
        return -TU_EFAULT;
    for (;;) {
        auto message = input;
        const auto result = call(message, generation(file));
        if (result != -TU_EAGAIN)
            return result >= -4095 && result <= long(input.size) ? result : -TU_EIO;
        const auto waited = await(file, true);
        if (waited)
            return waited;
    }
}

const vfs::Operations operations{
    .read = read,
    .write = write,
    .ioctl = nullptr,
    .release = nullptr,
    .ready = ready,
    .source = [](vfs::File&) { return &poll; },
    .stat =
        [](vfs::File&, tunix_stat& out) {
            out = {};
            out.st_mode = 0010000 | 0600;
            out.st_nlink = 1;
        },
    .transferable = true // Leaf: an immutable incarnation, no file/table/process references.
};

bool matches(const vfs::File& file) {
    return file.operations == &operations;
}

bool eligible(user::Process&, vfs::File& file) {
    LockedIrq guard(lock);
    return connected && generation(file) == incarnation;
}

user::Space* pin_owner(vfs::File& file, uint64_t& value) {
    LockedIrq guard(lock);
    if (!connected || !owner || generation(file) != incarnation)
        return nullptr;
    value = incarnation;
    user::retain_space(*owner->space);
    return owner->space;
}

long attach(vfs::File&, uint64_t identity, uint64_t value, const uintptr_t (&addresses)[3]) {
    tunix_stream_message message{};
    message.operation = TU_STREAM_ATTACH;
    message.token = identity;
    const tunix_stream_attachment mapping{addresses[0], addresses[1], addresses[2]};
    __builtin_memcpy(message.data, &mapping, sizeof(mapping));
    message.size = sizeof(mapping);
    return call(message, value);
}

bool detach(vfs::File&, uint64_t identity, uint64_t value) {
    tunix_stream_message message{};
    message.operation = TU_STREAM_DETACH;
    message.token = identity;
    // The pool closes admission before this RPC. Without confirmation it keeps
    // inert server VAs, so even a worker retaining pointers cannot see new data.
    return call(message, value) == 0;
}

bool activate(uint64_t value, uint32_t* open) {
    LockedIrq guard(lock);
    if (!connected || incarnation != value || !owner ||
        user::active_service_role(*owner) != service_image::Role::stream)
        return false;
    __atomic_store_n(open, 1u, __ATOMIC_RELEASE);
    return true;
}

void kick() {
    {
        LockedIrq guard(lock);
        kicked = true;
    }
    events.wake_one();
}

const service_binding::Backend backend{TU_INTERFACE_STREAM,
                                       [] {
                                           if (!authority.lock())
                                               debug::panic("stream",
                                                            "authority outside thread context");
                                       },
                                       [] { authority.unlock(); },
                                       matches,
                                       eligible,
                                       pin_owner,
                                       attach,
                                       detach,
                                       activate,
                                       kick};

long open(unsigned flags, int scope) {
    if ((flags & ~(TU_O_ACCMODE | TU_O_NONBLOCK | TU_O_CLOEXEC)) ||
        (flags & TU_O_ACCMODE) == TU_O_ACCMODE)
        return -TU_EINVAL;
    user::Process* provider = nullptr;
    const auto error =
        ipc::service_provider(scope, uint32_t(service_image::Role::stream), provider);
    if (error)
        return error;
    uint64_t value = 0;
    {
        LockedIrq guard(lock);
        if (connected && provider == owner)
            value = incarnation;
    }
    user::put(*provider);
    if (!value)
        return -TU_EIO;
    auto* storage = memory::allocate(sizeof(vfs::File));
    if (!storage)
        return -TU_ENOMEM;
    auto* file = new (storage) vfs::File;
    file->operations = &operations;
    file->flags = flags & ~TU_O_CLOEXEC;
    file->context = reinterpret_cast<void*>(value);
    auto& process = *user::current_task()->process;
    const auto result = vfs::install_reference(*process.files, *file, flags & TU_O_CLOEXEC);
    vfs::put(file);
    return result;
}
}

constinit service_binding::Pool bindings{backend};

void retire(user::Process& process) {
    Request* retired;
    {
        LockedIrq guard(lock);
        if (owner != &process)
            return;
        retired = disconnect_locked();
    }
    retire_requests(retired);
}

long control(unsigned operation, uintptr_t address, uint64_t scope) {
    if (operation == TU_STREAM_OPEN)
        return scope < vfs::max_descriptors && address <= UINT32_MAX
                   ? open(unsigned(address), int(scope))
                   : -TU_EINVAL;
    if (scope)
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    if (user::active_service_role(process) != service_image::Role::stream)
        return -TU_EPERM;
    if (operation == TU_STREAM_BIND) {
        if (address)
            return -TU_EINVAL;
        LockedIrq guard(lock);
        if (connected || owner)
            return -TU_EBUSY;
        if (incarnation == UINT64_MAX)
            return -TU_EOVERFLOW;
        if (last_owner == process.incarnation)
            return -TU_EIO;
        last_owner = process.incarnation;
        ++incarnation;
        owner = &process;
        connected = writable = true;
        readable = kicked = false;
        return 0;
    }
    if (operation != TU_STREAM_NEXT && operation != TU_STREAM_REPLY && operation != TU_STREAM_WAKE)
        return -TU_EINVAL;
    tunix_stream_message message{};
    if (operation != TU_STREAM_NEXT &&
        !user::copy_from(*process.space, &message, address, sizeof(message)))
        return -TU_EFAULT;
    if (message.size > TU_STREAM_TRANSFER || message.readable > 1 || message.writable > 1 ||
        message.reserved)
        return -TU_EINVAL;
    if (operation != TU_STREAM_NEXT) {
        {
            LockedIrq guard(lock);
            if (!connected || owner != &process)
                return -TU_EIO;
            if (operation == TU_STREAM_REPLY) {
                auto* node = requests.find(message.id);
                auto* reply = node ? static_cast<Request*>(node->object) : nullptr;
                if (!reply || !reply->fetched || reply->incarnation != incarnation)
                    return -TU_EINVAL;
                if (reply->previous)
                    reply->previous->next = reply->next;
                else
                    active = reply->next;
                if (reply->next)
                    reply->next->previous = reply->previous;
                reply->message = message;
                finish(*reply);
            } else if (message.id)
                return -TU_EINVAL;
            readable = message.readable;
            writable = message.writable;
        }
        notify();
        return 0;
    }
    const auto work = [](void*) {
        LockedIrq guard(lock);
        return !connected || kicked || first;
    };
    events.wait(work, nullptr, clock::now() + 1000000ull, true);
    {
        LockedIrq guard(lock);
        if (!connected || owner != &process)
            return -TU_EIO;
        kicked = false;
        if (!first)
            return -TU_EAGAIN;
        auto* request = first;
        first = request->queue_next;
        if (!first)
            last = nullptr;
        message = request->message;
        request->fetched = true;
    }
    if (!user::copy_to(*process.space, address, &message, sizeof(message))) {
        retire(process);
        return -TU_EFAULT;
    }
    return 0;
}
}
