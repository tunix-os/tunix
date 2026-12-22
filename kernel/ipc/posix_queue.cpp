// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/ipc_namespace.hpp>
#include <kernel/ipc_queue_limits.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/tuning.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
struct PosixQueue;

struct PosixQueueNotification {
    PosixQueue* queue;
    user::Process* owner;
    vfs::File* description; ///< Compared only while the registering description is live.
    user::QueuedSignal* signal;
    bool callback = false;
    PosixQueueNotification** previous = nullptr;
    PosixQueueNotification* next = nullptr;
};

struct Message {
    ObjectNode order;
    unsigned length;
    unsigned priority;

    unsigned char* data() {
        return reinterpret_cast<unsigned char*>(this + 1);
    }
};

struct PosixQueue {
    unsigned references = 1;
    uint32_t uid, gid, mode;
    IpcName name;
    user::UserAccount* account = nullptr;
    size_t charge_bytes;
    SpinLock lock;
    unsigned capacity, payload, count = 0;
    unsigned waiting_receivers = 0;
    PosixQueueNotification* notification = nullptr;
    bool receiving = false;
    ObjectIndex messages;
    uint64_t order = 0, sequence = 0;
    thread::WaitQueue changed;
    PollSource events;

    char* text() {
        return reinterpret_cast<char*>(this + 1);
    }
};

namespace {
using Queue = PosixQueue;
SpinLock notifications_lock; ///< Process membership, then Queue::lock if both are needed.
size_t allocated;

struct RegistryGuard {
    thread::Mutex& registry_lock = current_namespace().queue_lock;

    RegistryGuard() {
        if (!registry_lock.lock())
            debug::panic("mqueue", "namespace outside thread context");
    }

    ~RegistryGuard() {
        registry_lock.unlock();
    }
};

void put(Queue& queue) {
    if (__atomic_sub_fetch(&queue.references, 1u, __ATOMIC_ACQ_REL))
        return;
    while (auto* node = queue.messages.lower_bound(0)) {
        queue.messages.remove(*node);
        ipc::funded::deallocate(node->object);
    }
    if (queue.account) {
        user::release_message_queue(*queue.account, queue.charge_bytes);
        __atomic_sub_fetch(&allocated, size_t(1), __ATOMIC_RELEASE);
    }
    queue.~Queue();
    ipc::funded::deallocate(&queue);
}

void unlink_notification(PosixQueueNotification& notification) {
    if (!notification.previous)
        return;
    *notification.previous = notification.next;
    if (notification.next)
        notification.next->previous = notification.previous;
    notification.previous = nullptr;
    notification.next = nullptr;
}

void finish_notification(PosixQueueNotification* notification, bool deliver) {
    if (!notification)
        return;
    if (deliver) {
        {
            LockedIrq membership(notifications_lock);
            unlink_notification(*notification);
        }
    }
    if (notification->callback)
        user::publish_callback(*notification->owner, notification->signal, deliver);
    else if (deliver)
        user::publish_signal(*notification->owner, notification->signal);
    else
        user::drop_prepared_signal(notification->signal);
    user::put(*notification->owner);
    put(*notification->queue);
    ipc::funded::deallocate(notification);
}

void cancel_notification(vfs::File& file, user::Process* owner = nullptr,
                         bool match_description = true) {
    auto& queue = *static_cast<Queue*>(file.context);
    PosixQueueNotification* removed = nullptr;
    {
        LockedIrq membership(notifications_lock);
        LockedIrq lock(queue.lock);
        auto* notification = queue.notification;
        if (notification && (!match_description || notification->description == &file) &&
            (!owner || notification->owner == owner)) {
            removed = notification;
            queue.notification = nullptr;
            unlink_notification(*notification);
        }
    }
    finish_notification(removed, false);
}

void close_last(vfs::File& file) {
    cancel_notification(file);
}

void release(vfs::File& file) {
    if (file.context)
        put(*static_cast<Queue*>(file.context));
}

void notify(Queue& queue) {
    queue.changed.wake_all();
    queue.events.notify();
}

void publish(Queue& queue) {
    __atomic_add_fetch(&queue.sequence, 1, __ATOMIC_RELEASE);
}

unsigned ready(vfs::File& file) {
    auto& queue = *static_cast<Queue*>(file.context);
    LockedIrq guard(queue.lock);
    const unsigned mode = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
    return ((queue.count && mode != TU_O_WRONLY) ? TU_POLLIN : 0) |
           ((queue.count < queue.capacity && mode != TU_O_RDONLY) ? TU_POLLOUT : 0);
}

PollSource* source(vfs::File& file) {
    return &static_cast<Queue*>(file.context)->events;
}

const vfs::Operations operations{.read = nullptr,
                                 .write = nullptr,
                                 .ioctl = nullptr,
                                 .release = release,
                                 .ready = ready,
                                 .source = source,
                                 .close_last = close_last,
                                 .mandatory_cloexec = true};

struct Lease {
    vfs::File* file = nullptr;
    long error;

    Lease(int fd, uint64_t rights) {
        error = vfs::get(*user::current_task()->process->files, fd, rights, file);
        if (!error && file->operations != &operations)
            error = -TU_EBADF;
    }

    ~Lease() {
        if (file)
            vfs::put(file);
    }
};

thread::WaitResult wait(Queue& queue, uint64_t sequence, uint64_t deadline, bool realtime) {
    struct Context {
        Queue* queue;
        uint64_t sequence;
    } context{&queue, sequence};

    user::InterruptWait registration(queue.changed);
    const auto changed = [](void* p) {
        auto& context = *static_cast<Context*>(p);
        return __atomic_load_n(&context.queue->sequence, __ATOMIC_ACQUIRE) != context.sequence;
    };
    return realtime ? queue.changed.wait_realtime(changed, &context, deadline, true)
                    : queue.changed.wait(changed, &context, deadline, true);
}

long deadline_from(uintptr_t address, uint64_t& deadline) {
    deadline = UINT64_MAX;
    if (!address)
        return 0;
    tunix_timespec time;
    if (!user::copy_from(*user::current_task()->process->space, &time, address, sizeof(time)))
        return -TU_EFAULT;
    if (time.tv_nsec < 0 || time.tv_nsec >= 1000000000 ||
        (time.tv_sec >= 0 && uint64_t(time.tv_sec) > (UINT64_MAX - 1 - time.tv_nsec) / 1000000000))
        return -TU_EINVAL;
    deadline = time.tv_sec < 0 ? 0 : uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
    return 0;
}
}

long posix_queue_open(uintptr_t address, unsigned flags, unsigned mode, uintptr_t attributes) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if ((flags & ~(TU_O_ACCMODE | TU_O_CREAT | TU_O_EXCL | TU_O_NONBLOCK | TU_O_CLOEXEC)) ||
        (flags & TU_O_ACCMODE) == TU_O_ACCMODE)
        return -TU_EINVAL;
    char name[ipc_name_bytes];
    const auto length = read_ipc_name(*process.space, address, name);
    if (length < 0)
        return length;

    const auto max_messages = tuning::get(tuning::mqueue_msg_max);
    const auto max_payload = tuning::get(tuning::mqueue_msgsize_max);
    const auto default_messages = tuning::get(tuning::mqueue_msg_default);
    const auto default_payload = tuning::get(tuning::mqueue_msgsize_default);
    const bool privileged = (flags & TU_O_CREAT) && user::may_administer_machine(process);
    tunix_mq_attr attr{0, long(default_messages < max_messages ? default_messages : max_messages),
                       long(default_payload < max_payload ? default_payload : max_payload), 0};
    const bool copied = !(flags & TU_O_CREAT) || !attributes ||
                        user::copy_from(*process.space, &attr, attributes, sizeof(attr));
    const auto credentials = user::credentials(process);
    const auto mask = user::creation_mask(process);
    const auto key = IpcNames::key(name, length);

    RegistryGuard guard;
    auto& entries = current_namespace().queues;
    auto* queue = static_cast<Queue*>(entries.find(key, name, length));
    const bool created = !queue;
    if (created) {
        if (!(flags & TU_O_CREAT))
            return -TU_ENOENT;
        if (!copied)
            return -TU_EFAULT;
        if (attr.mq_maxmsg <= 0 ||
            uint64_t(attr.mq_maxmsg) > (privileged ? queue_limits::hard_messages : max_messages) ||
            attr.mq_msgsize <= 0 ||
            uint64_t(attr.mq_msgsize) > (privileged ? queue_limits::hard_payload : max_payload))
            return -TU_EINVAL;
        auto* storage = ipc::funded::allocate(sizeof(Queue) + length + 1, alignof(Queue));
        if (!storage)
            return -TU_ENOMEM;
        queue = new (storage) Queue{};
        queue->capacity = attr.mq_maxmsg;
        queue->payload = attr.mq_msgsize;
        queue->uid = credentials.user.effective;
        queue->gid = credentials.group.effective;
        queue->mode = mode & ~mask & 0777;
        queue->name = {{}, nullptr, queue->text(), size_t(length), queue};
        x86::copy_ram(queue->text(), name, length + 1);
        // Reserve worst-case payload and ordering metadata; allocate actual
        // message storage when a sender supplies bytes.
        queue->charge_bytes = size_t(queue->capacity) * (sizeof(Message) + queue->payload);
        const auto error =
            user::reserve_message_queue(process, queue->charge_bytes, queue->account);
        if (error) {
            put(*queue);
            return error;
        }
        // Name transactions are local. Reserve the global count before
        // publication so concurrent namespaces cannot both claim the last slot.
        const size_t count = __atomic_fetch_add(&allocated, size_t(1), __ATOMIC_ACQ_REL);
        if (!privileged && count >= tuning::get(tuning::mqueue_queues_max)) {
            put(*queue);
            return -TU_ENOSPC;
        }
    } else {
        if ((flags & (TU_O_CREAT | TU_O_EXCL)) == (TU_O_CREAT | TU_O_EXCL))
            return -TU_EEXIST;
        const auto access = flags & TU_O_ACCMODE;
        if (!credentials.allows(queue->mode, queue->uid, queue->gid,
                                access == TU_O_RDONLY   ? 4
                                : access == TU_O_WRONLY ? 2
                                                        : 6))
            return -TU_EACCES;
    }

    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage) {
        if (created)
            put(*queue);
        return -TU_ENOMEM;
    }
    auto& file = *new (storage) vfs::File{};
    file.operations = &operations;
    file.flags = flags & (TU_O_ACCMODE | TU_O_NONBLOCK);
    file.context = queue;
    __atomic_add_fetch(&queue->references, 1u, __ATOMIC_RELAXED);
    const auto installed = vfs::install_reference(*process.files, file, true);
    vfs::put(&file);
    if (created) {
        if (installed >= 0)
            entries.insert(queue->name, key);
        else
            put(*queue);
    }
    return installed;
}

long posix_queue_unlink(uintptr_t address) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    char name[ipc_name_bytes];
    const auto length = read_ipc_name(*process.space, address, name);
    if (length < 0)
        return length;
    const auto key = IpcNames::key(name, length);
    const auto credentials = user::credentials(process);
    Queue* queue;
    {
        RegistryGuard guard;
        auto& entries = current_namespace().queues;
        queue = static_cast<Queue*>(entries.find(key, name, length));
        if (!queue)
            return -TU_ENOENT;
        if (credentials.user.effective && credentials.user.effective != queue->uid)
            return -TU_EACCES;
        entries.remove(queue->name, key);
    }
    put(*queue);
    return 0;
}

long posix_queue_attributes(int fd, uintptr_t input, uintptr_t output) {
    Lease lease(fd, TU_RIGHT_STAT | (input ? TU_RIGHT_SETFL : 0));
    if (lease.error)
        return lease.error;
    auto& process = *user::current_task()->process;
    tunix_mq_attr requested{}, previous{};
    if (input && !user::copy_from(*process.space, &requested, input, sizeof(requested)))
        return -TU_EFAULT;
    if (input && (requested.mq_flags & ~TU_O_NONBLOCK))
        return -TU_EINVAL;

    struct FlagGuard {
        vfs::File* file;
        bool acquired;

        ~FlagGuard() {
            if (acquired)
                file->flags_lock.unlock();
        }
    } flag_guard{lease.file, input != 0 && vfs::lock(lease.file->flags_lock)};

    if (input && !flag_guard.acquired)
        return -TU_EINTR;
    auto& queue = *static_cast<Queue*>(lease.file->context);
    {
        LockedIrq guard(queue.lock);
        previous = {long(__atomic_load_n(&lease.file->flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK),
                    long(queue.capacity), long(queue.payload), long(queue.count)};
    }
    if (output && !user::copy_to(*process.space, output, &previous, sizeof(previous)))
        return -TU_EFAULT;
    if (input) {
        auto flags = __atomic_load_n(&lease.file->flags, __ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(&lease.file->flags, &flags,
                                            (flags & ~TU_O_NONBLOCK) | unsigned(requested.mq_flags),
                                            false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        }
    }
    return 0;
}

long posix_queue_transfer(int fd, uintptr_t address, size_t bytes, uintptr_t priority,
                          uintptr_t timeout, bool send, bool realtime) {
    Lease lease(fd, send ? TU_RIGHT_WRITE : TU_RIGHT_READ);
    if (lease.error)
        return lease.error;
    auto& file = *lease.file;
    const unsigned mode = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
    if ((send && mode == TU_O_RDONLY) || (!send && mode == TU_O_WRONLY))
        return -TU_EBADF;
    auto& queue = *static_cast<Queue*>(file.context);
    auto& process = *user::current_task()->process;
    if ((send && bytes > queue.payload) || (!send && bytes < queue.payload))
        return -TU_EMSGSIZE;
    if (send && priority >= queue_limits::priorities)
        return -TU_EINVAL;
    uint64_t deadline;
    auto error = deadline_from(timeout, deadline);
    if (error)
        return error;

    struct Pending {
        Message* message = nullptr;

        ~Pending() {
            ipc::funded::deallocate(message);
        }
    } pending;

    if (send) {
        auto* storage = ipc::funded::allocate(sizeof(Message) + bytes, alignof(Message));
        if (!storage)
            return -TU_ENOMEM;
        pending.message = new (storage) Message{{}, unsigned(bytes), unsigned(priority)};
        if (bytes && !user::copy_from(*process.space, pending.message->data(), address, bytes))
            return -TU_EFAULT;
    }
    for (;;) {
        uint64_t sequence;
        Message* selected = nullptr;
        bool waiting_receiver = false;
        PosixQueueNotification* fired = nullptr;
        {
            LockedIrq guard(queue.lock);
            if (send && queue.count < queue.capacity) {
                if (!queue.count)
                    queue.order = 0;
                if (queue.order == UINT64_MAX)
                    return -TU_EOVERFLOW;
                selected = pending.message;
                const auto rank = queue_limits::priorities - 1 - selected->priority;
                const auto key = (static_cast<unsigned __int128>(rank) << 64) | ++queue.order;
                if (!queue.messages.insert(selected->order, key, selected))
                    debug::panic("mqueue", "duplicate message order");
                pending.message = nullptr;
                if (!queue.count && !queue.waiting_receivers) {
                    fired = queue.notification;
                    queue.notification = nullptr;
                }
                ++queue.count;
                publish(queue);
            } else if (!send && queue.count && !queue.receiving) {
                selected = static_cast<Message*>(queue.messages.lower_bound(0)->object);
                queue.receiving = true;
            } else if (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK)
                return -TU_EAGAIN;
            else if (!send && !queue.count) {
                ++queue.waiting_receivers;
                waiting_receiver = true;
            }
            sequence = __atomic_load_n(&queue.sequence, __ATOMIC_RELAXED);
        }
        if (selected) {
            if (send) {
                notify(queue);
                finish_notification(fired, true);
                return 0;
            }
            const auto length = selected->length;
            const bool success =
                (!length || user::copy_to(*process.space, address, selected->data(), length)) &&
                (!priority || user::copy_to(*process.space, priority, &selected->priority,
                                            sizeof(selected->priority)));
            {
                LockedIrq guard(queue.lock);
                if (success) {
                    // A higher-priority sender may have inserted during copyout.
                    if (!queue.messages.remove(selected->order))
                        debug::panic("mqueue", "missing reserved message");
                    --queue.count;
                }
                queue.receiving = false;
                publish(queue);
            }
            if (success)
                ipc::funded::deallocate(selected);
            notify(queue);
            return success ? long(length) : -TU_EFAULT;
        }
        const auto result = wait(queue, sequence, deadline, realtime && timeout);
        if (waiting_receiver) {
            LockedIrq guard(queue.lock);
            --queue.waiting_receivers;
        }
        if (result == thread::WaitResult::interrupted)
            return -TU_EINTR;
        if (result == thread::WaitResult::timed_out)
            return -TU_ETIMEDOUT;
        if (result == thread::WaitResult::clock_unavailable)
            return -TU_EIO;
        if (result == thread::WaitResult::invalid)
            return -TU_EINVAL;
    }
}

long posix_queue_notify(int fd, uintptr_t address) {
    Lease lease(fd, TU_RIGHT_POLL);
    if (lease.error)
        return lease.error;
    auto& process = *user::current_task()->process;
    auto& queue = *static_cast<Queue*>(lease.file->context);
    if (!address) {
        cancel_notification(*lease.file, &process, false);
        return 0;
    }
    tunix_sigevent request;
    if (!user::copy_from(*process.space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    const bool callback = request.notify == TU_SIGEV_THREAD;
    if (callback
            ? (request.signo || !user::callback_token(request.value))
            : request.notify != TU_SIGEV_NONE && (request.notify != TU_SIGEV_SIGNAL ||
                                                  request.signo < 1 || request.signo > TU_SIGRTMAX))
        return -TU_EINVAL;

    // Check contention before allocating and again when installing.
    {
        LockedIrq lock(queue.lock);
        if (queue.notification)
            return -TU_EBUSY;
    }
    auto* storage =
        ipc::funded::allocate(sizeof(PosixQueueNotification), alignof(PosixQueueNotification));
    if (!storage)
        return -TU_ENOMEM;
    auto* notification =
        new (storage) PosixQueueNotification{&queue, &process, lease.file, nullptr, callback};
    if (request.notify != TU_SIGEV_NONE) {
        const auto credentials = user::credentials(process);
        const tunix_siginfo_v2 info{
            {request.signo, -3, 0, 0, {request.value}}, credentials.user.real, 0};
        notification->signal = callback ? user::prepare_callback(process, request.value)
                                        : user::prepare_signal(process, info);
        if (!notification->signal) {
            ipc::funded::deallocate(notification);
            return -TU_EAGAIN;
        }
    }
    user::retain(process);
    __atomic_add_fetch(&queue.references, 1u, __ATOMIC_RELAXED);
    long result = 0;
    vfs::File* current = nullptr;
    {
        LockedIrq membership(notifications_lock);
        LockedIrq lock(queue.lock);
        if (queue.notification)
            result = -TU_EBUSY;
        else if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE))
            result = -TU_EBADF;
        else if (!(result = vfs::get(*process.files, fd, TU_RIGHT_POLL, current)) &&
                 current != lease.file)
            result = -TU_EBADF;
        if (!result) {
            notification->previous = &process.queue_notifications;
            notification->next = process.queue_notifications;
            if (notification->next)
                notification->next->previous = &notification->next;
            process.queue_notifications = notification;
            queue.notification = notification;
            notification = nullptr;
        }
    }
    if (current)
        vfs::put(current);
    if (notification && callback) {
        // A refused registration remains unpublished. Libc rolls back its
        // own token on syscall failure, without a retirement notification.
        notification->callback = false;
    }
    finish_notification(notification, false);
    return result;
}

long posix_queue_close(int fd) {
    Lease lease(fd, 0);
    if (lease.error)
        return lease.error;
    auto& process = *user::current_task()->process;
    const auto result = vfs::close(*process.files, fd);
    if (!result)
        cancel_notification(*lease.file, &process);
    return result;
}

void retire_posix_queue_notifications(user::Process& process) {
    for (;;) {
        PosixQueueNotification* removed = nullptr;
        {
            LockedIrq membership(notifications_lock);
            auto* notification = process.queue_notifications;
            if (!notification)
                return;
            auto& queue = *notification->queue;
            LockedIrq lock(queue.lock);
            if (queue.notification == notification) {
                queue.notification = nullptr;
                removed = notification;
            }
            // A sender may already own the record. It owns the final release.
            unlink_notification(*notification);
        }
        finish_notification(removed, false);
    }
}

void retire_posix_queues(Namespace& names) {
    while (auto* owner = names.queues.take_first())
        put(*static_cast<Queue*>(owner));
}
}
