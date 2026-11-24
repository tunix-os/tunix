#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/ram_copy.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
namespace {
constexpr unsigned max_queues = 64, max_messages = 64, max_payload = 4096;
}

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
    unsigned length = 0, priority = 0;
    int next = -1;
    bool used = false;
};

struct PosixQueue {
    unsigned references = 1;
    uint32_t uid, gid, charge, mode;
    char name[64]{};
    SpinLock lock;
    unsigned capacity, payload, count = 0;
    unsigned waiting_receivers = 0;
    PosixQueueNotification* notification = nullptr;
    bool receiving = false;
    int first = -1;
    uint64_t sequence = 0;
    thread::WaitQueue changed;
    PollSource events;
    unsigned char* storage;
    Message messages[max_messages];
};

namespace {
using Queue = PosixQueue;
SpinLock registry_lock;
SpinLock notifications_lock; ///< Process membership, then Queue::lock if both are needed.
Queue* entries[max_queues];
unsigned allocated;

struct Charge {
    uint32_t uid;
    unsigned count;
} charges[max_queues];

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
    for (unsigned i = 0; i < 64; ++i) {
        if (address > UINTPTR_MAX - i || !user::copy_from(space, name + i, address + i, 1))
            return -TU_EFAULT;
        if (!name[i])
            return i > 1 ? 0 : -TU_EINVAL;
        if ((!i && name[i] != '/') || (i && name[i] == '/'))
            return -TU_EINVAL;
    }
    return -TU_ENAMETOOLONG;
}

void destroy(Queue& queue) {
    memory::deallocate(queue.storage);
    queue.~Queue();
    memory::deallocate(&queue);
}

void put(Queue& queue) {
    if (__atomic_sub_fetch(&queue.references, 1u, __ATOMIC_ACQ_REL))
        return;
    {
        LockedIrq guard(registry_lock);
        --allocated;
        for (auto& charge : charges)
            if (charge.count && charge.uid == queue.charge) {
                --charge.count;
                break;
            }
    }
    destroy(queue);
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
    memory::deallocate(notification);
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
    char name[64]{};
    auto error = name_from(address, name);
    if (error)
        return error;
    tunix_mq_attr attr{0, 16, 4096, 0};
    long creation_error = -TU_ENOENT;
    Queue* candidate = nullptr;
    if (flags & TU_O_CREAT) {
        creation_error = 0;
        if (attributes && !user::copy_from(*process.space, &attr, attributes, sizeof(attr)))
            creation_error = -TU_EFAULT;
        else if (attr.mq_maxmsg <= 0 || attr.mq_maxmsg > max_messages || attr.mq_msgsize <= 0 ||
                 attr.mq_msgsize > max_payload)
            creation_error = -TU_EINVAL;
        if (!creation_error) {
            auto* storage = memory::allocate(sizeof(Queue), alignof(Queue));
            if (!storage)
                creation_error = -TU_ENOMEM;
            else {
                candidate = new (storage) Queue{};
                candidate->storage =
                    static_cast<unsigned char*>(memory::allocate(attr.mq_maxmsg * attr.mq_msgsize));
                if (!candidate->storage) {
                    destroy(*candidate);
                    candidate = nullptr;
                    creation_error = -TU_ENOMEM;
                } else {
                    candidate->capacity = unsigned(attr.mq_maxmsg);
                    candidate->payload = unsigned(attr.mq_msgsize);
                    for (unsigned i = 0; i < 64; ++i)
                        candidate->name[i] = name[i];
                }
            }
        }
    }
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage) {
        if (candidate)
            destroy(*candidate);
        return -TU_ENOMEM;
    }
    auto& file = *new (storage) vfs::File{};
    file.operations = &operations;
    file.flags = flags & (TU_O_ACCMODE | TU_O_NONBLOCK);
    const auto credentials = user::credentials(process);
    const auto mask = user::creation_mask(process);

    struct Context {
        Queue* candidate;
        vfs::File* file;
        const char* name;
        security::Credentials credentials;
        unsigned flags, mode;
        long result, creation_error;
        bool called = false;
    } context{candidate,           &file,      name,          credentials, flags,
              mode & ~mask & 0777, -TU_EMFILE, creation_error};

    vfs::Descriptor description{&file, TU_RIGHT_ALL, true};
    const auto installed = vfs::install_received(
        *process.files, &description, 1, true,
        [](void* pointer, const int* slots, unsigned count) {
            auto& context = *static_cast<Context*>(pointer);
            context.called = true;
            if (!count)
                return false;
            LockedIrq guard(registry_lock);
            Queue* queue = nullptr;
            unsigned empty = max_queues;
            for (unsigned i = 0; i < max_queues; ++i) {
                if (!entries[i])
                    empty = i;
                else if (equal(entries[i]->name, context.name))
                    queue = entries[i];
            }
            if (queue) {
                if ((context.flags & (TU_O_CREAT | TU_O_EXCL)) == (TU_O_CREAT | TU_O_EXCL))
                    context.result = -TU_EEXIST;
                else {
                    const unsigned access = (context.flags & TU_O_ACCMODE) == TU_O_RDONLY   ? 4
                                            : (context.flags & TU_O_ACCMODE) == TU_O_WRONLY ? 2
                                                                                            : 6;
                    context.result =
                        context.credentials.allows(queue->mode, queue->uid, queue->gid, access)
                            ? slots[0]
                            : -TU_EACCES;
                }
            } else if (!context.candidate)
                context.result = context.creation_error;
            else {
                Charge* charge = nullptr;
                Charge* free_charge = nullptr;
                for (auto& entry : charges) {
                    if (entry.count && entry.uid == context.credentials.user.real)
                        charge = &entry;
                    if (!entry.count)
                        free_charge = &entry;
                }
                if (allocated == max_queues || empty == max_queues ||
                    (charge && charge->count == 16))
                    context.result = -TU_ENOSPC;
                else {
                    if (!charge) {
                        charge = free_charge;
                        *charge = {context.credentials.user.real, 0};
                    }
                    ++charge->count;
                    ++allocated;
                    queue = context.candidate;
                    context.candidate = nullptr;
                    queue->uid = context.credentials.user.effective;
                    queue->gid = context.credentials.group.effective;
                    queue->charge = context.credentials.user.real;
                    queue->mode = context.mode;
                    entries[empty] = queue;
                    context.result = slots[0];
                }
            }
            if (context.result < 0)
                return false;
            __atomic_add_fetch(&queue->references, 1u, __ATOMIC_RELAXED);
            context.file->context = queue;
            return true;
        },
        &context);
    if (context.candidate)
        destroy(*context.candidate);
    vfs::put(&file);
    return installed < 0 && !context.called ? installed : context.result;
}

long posix_queue_unlink(uintptr_t address) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    char name[64]{};
    auto error = name_from(address, name);
    if (error)
        return error;
    const auto credentials = user::credentials(process);
    Queue* queue = nullptr;
    {
        LockedIrq guard(registry_lock);
        for (auto& entry : entries)
            if (entry && equal(entry->name, name)) {
                if (credentials.user.effective && credentials.user.effective != entry->uid)
                    return -TU_EACCES;
                queue = entry;
                entry = nullptr;
                break;
            }
    }
    if (!queue)
        return -TU_ENOENT;
    put(*queue); // Existing descriptors retain the anonymous queue.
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
    if (send && priority >= 32768)
        return -TU_EINVAL;
    uint64_t deadline;
    auto error = deadline_from(timeout, deadline);
    if (error)
        return error;
    unsigned char staging[max_payload];
    if (send && bytes && !user::copy_from(*process.space, staging, address, bytes))
        return -TU_EFAULT;
    for (;;) {
        uint64_t sequence;
        int selected = -1;
        unsigned length = 0, selected_priority = 0;
        bool waiting_receiver = false;
        PosixQueueNotification* fired = nullptr;
        {
            LockedIrq guard(queue.lock);
            if (send && queue.count < queue.capacity) {
                selected = 0;
                while (queue.messages[selected].used)
                    ++selected;
                auto& message = queue.messages[selected];
                message = {unsigned(bytes), unsigned(priority), -1, true};
                x86::copy_ram(queue.storage + selected * queue.payload, staging, bytes);
                int* link = &queue.first;
                while (*link != -1 && queue.messages[*link].priority >= priority)
                    link = &queue.messages[*link].next;
                message.next = *link;
                *link = selected;
                if (!queue.count && !queue.waiting_receivers) {
                    fired = queue.notification;
                    queue.notification = nullptr;
                }
                ++queue.count;
                publish(queue);
            } else if (!send && queue.count && !queue.receiving) {
                selected = queue.first;
                const auto& message = queue.messages[selected];
                length = message.length;
                selected_priority = message.priority;
                queue.receiving = true;
                x86::copy_ram(staging, queue.storage + selected * queue.payload, length);
            } else if (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK)
                return -TU_EAGAIN;
            else if (!send && !queue.count) {
                ++queue.waiting_receivers;
                waiting_receiver = true;
            }
            sequence = __atomic_load_n(&queue.sequence, __ATOMIC_RELAXED);
        }
        if (selected != -1) {
            if (send) {
                notify(queue);
                finish_notification(fired, true);
                return 0;
            }
            const bool success =
                (!length || user::copy_to(*process.space, address, staging, length)) &&
                (!priority || user::copy_to(*process.space, priority, &selected_priority,
                                            sizeof(selected_priority)));
            {
                LockedIrq guard(queue.lock);
                if (success) {
                    // A higher-priority sender may have inserted before our
                    // reserved record while copyout ran. Remove by identity.
                    int* link = &queue.first;
                    while (*link != selected)
                        link = &queue.messages[*link].next;
                    *link = queue.messages[selected].next;
                    queue.messages[selected].used = false;
                    --queue.count;
                }
                queue.receiving = false;
                publish(queue);
            }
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
    if (callback ? (request.signo || !user::callback_token(request.value)) :
        request.notify != TU_SIGEV_NONE && (request.notify != TU_SIGEV_SIGNAL ||
        request.signo < 1 || request.signo > TU_SIGRTMAX))
        return -TU_EINVAL;

    // Check contention before allocating and again when installing.
    {
        LockedIrq lock(queue.lock);
        if (queue.notification)
            return -TU_EBUSY;
    }
    auto* storage = memory::allocate(sizeof(PosixQueueNotification), alignof(PosixQueueNotification));
    if (!storage)
        return -TU_ENOMEM;
    auto* notification =
        new (storage) PosixQueueNotification{&queue, &process, lease.file, nullptr, callback};
    if (request.notify != TU_SIGEV_NONE) {
        const auto credentials = user::credentials(process);
        const tunix_siginfo_v2 info{{request.signo, -3, 0, 0, {request.value}},
                                    credentials.user.real, 0};
        notification->signal = callback ? user::prepare_callback(process, request.value)
                                        : user::prepare_signal(process, info);
        if (!notification->signal) {
            memory::deallocate(notification);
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
}
