// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/smp.hpp>
#include <kernel/user_buffer.hpp>
#include <kernel/user_deadline.hpp>
#include <kernel/vfs_mutation.hpp>
#include <tunix/aio.h>
#include <limits.h>
#include <new>

namespace kernel::user {
namespace {
struct Request;

struct Observer {
    thread::WaitQueue queue;
    size_t remaining = 1; ///< Setup sentinel prevents premature WAIT_ALL completion.
    bool all, failed = false, ready = false;

    explicit Observer(bool wait_all) : all(wait_all) {}
};

struct WaitLink {
    Observer* observer = nullptr;
    WaitLink* next = nullptr;
    WaitLink** back = nullptr;
};

/** Ready-queue membership belongs to the description. Consecutive positioned
 * operations may run together; append and sync requests each form a fence. */
struct Lane {
    ObjectNode index;
    task_resource::Ticket charge;
    Request *first = nullptr, *last = nullptr;
    Lane *ready_prev = nullptr, *ready_next = nullptr;
    size_t running = 0, canceling = 0, preparing = 0;
    bool exclusive = false, ready = false;
};

struct Group {
    task_resource::Ticket charge;
    QueuedSignal* notice = nullptr;
    size_t remaining = 0;
    bool callback = false, deliver = true;
};

enum class RequestState { preparing, queued, running, complete };

struct Request {
    Request(Process& owner, const tunix_aio_request& spec) : owner(owner), spec(spec) {}

    Process& owner;
    const tunix_aio_request spec;
    ObjectNode index, by_file;
    task_resource::Ticket charge;
    Space* space = nullptr;
    vfs::File* file = nullptr;
    Lane* lane = nullptr;
    Request *prev = nullptr, *next = nullptr;
    QueuedSignal* notice = nullptr;
    Group* group = nullptr;
    WaitLink* waiters = nullptr;
    RequestState state = RequestState::preparing;
    bool fence = false, append = false;
    uint64_t write_ceiling = UINT64_MAX; ///< The submitting process's limit, in bytes.
    long result = 0;
};

SpinLock queue_lock; ///< Index and ready-queue changes only. No VFS work or allocation.
ObjectIndex lanes;
Lane *ready_first, *ready_last;
size_t workers_busy, pending_count;
thread::WaitQueue work;
uint64_t work_revision;
thread::Mutex worker_gate;
unsigned worker_count; ///< Worker creation is serialized separately from dispatch.

template <typename T, typename... Args> T* allocate(Args&&... args) {
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(T)) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(T), alignof(T));
    if (!storage)
        return nullptr;
    auto* object = new (storage) T{static_cast<Args&&>(args)...};
    charge.commit();
    object->charge = static_cast<task_resource::Ticket&&>(charge);
    return object;
}

template <typename T> void dispose(T* object) {
    if (object) {
        object->~T();
        memory::deallocate(object);
    }
}

unsigned __int128 file_key(vfs::File* file) {
    return static_cast<unsigned __int128>(reinterpret_cast<uintptr_t>(file)) << 64;
}

Lane* remove_empty_lane(Lane& lane) {
    if (lane.first || lane.running || lane.canceling || lane.preparing)
        return nullptr;
    lanes.remove(lane.index);
    return &lane;
}

Lane* prepare_lane(vfs::File& file) {
    const auto key = reinterpret_cast<uintptr_t>(&file);
    {
        LockedIrq guard(queue_lock);
        if (auto* node = lanes.find(key)) {
            auto* lane = static_cast<Lane*>(node->object);
            ++lane->preparing;
            return lane;
        }
    }
    auto* candidate = allocate<Lane>();
    Lane* lane = nullptr;
    {
        LockedIrq guard(queue_lock);
        if (auto* node = lanes.find(key))
            lane = static_cast<Lane*>(node->object);
        else if (candidate) {
            lanes.insert(candidate->index, key, candidate);
            lane = candidate;
            candidate = nullptr;
        }
        if (lane)
            ++lane->preparing;
    }
    dispose(candidate);
    return lane;
}

void unlink_ready(Lane& lane) {
    if (lane.ready_prev)
        lane.ready_prev->ready_next = lane.ready_next;
    else
        ready_first = lane.ready_next;
    if (lane.ready_next)
        lane.ready_next->ready_prev = lane.ready_prev;
    else
        ready_last = lane.ready_prev;
    lane.ready_next = lane.ready_prev = nullptr;
    lane.ready = false;
}

void refresh_ready(Lane& lane) {
    const bool eligible = lane.first && !lane.exclusive && (!lane.first->fence || !lane.running);
    if (eligible == lane.ready)
        return;
    if (!eligible) {
        unlink_ready(lane);
        return;
    }
    lane.ready = true;
    lane.ready_prev = ready_last;
    if (ready_last)
        ready_last->ready_next = &lane;
    else
        ready_first = &lane;
    ready_last = &lane;
    __atomic_add_fetch(&work_revision, uint64_t(1), __ATOMIC_RELEASE);
    work.wake_one();
}

void unlink_pending(Request& request) {
    auto& lane = *request.lane;
    if (request.prev)
        request.prev->next = request.next;
    else
        lane.first = request.next;
    if (request.next)
        request.next->prev = request.prev;
    else
        lane.last = request.prev;
    request.next = request.prev = nullptr;
    --pending_count;
}

void subscribe(WaitLink& link, WaitLink*& head, Observer& observer) {
    link = {&observer, head, &head};
    if (head)
        head->back = &link.next;
    head = &link;
    ++observer.remaining;
}

void unsubscribe(WaitLink& link) {
    if (!link.back)
        return;
    *link.back = link.next;
    if (link.next)
        link.next->back = link.back;
    link.back = nullptr;
}

void notify(Observer& observer, bool failed) {
    observer.failed |= failed;
    if ((--observer.remaining && observer.all) ||
        __atomic_load_n(&observer.ready, __ATOMIC_RELAXED))
        return;
    __atomic_store_n(&observer.ready, true, __ATOMIC_RELEASE);
    observer.queue.wake_one();
}

struct Revision {
    const uint64_t& address;
    uint64_t captured;

    static bool changed(void* context) {
        const auto& revision = *static_cast<Revision*>(context);
        return __atomic_load_n(&revision.address, __ATOMIC_ACQUIRE) != revision.captured;
    }
};

/** Publish only after the transfer has stopped touching user memory. The
 * process owns the result through aio_return; aio_active keeps the image
 * alive through backing release and notification. */
void finish(Request& request, long result, bool executed, bool deliver = true) {
    auto& owner = request.owner;
    auto* notice = request.notice;
    const bool callback = request.spec.completion.notify == TU_SIGEV_THREAD;
    auto* group = request.group;
    Lane* empty = nullptr;
    {
        LockedIrq guard(queue_lock);
        auto& lane = *request.lane;
        if (executed) {
            --workers_busy;
            --lane.running;
            lane.exclusive = false; // Only an executing fence can have set this.
        } else
            --lane.canceling;
        request.lane = nullptr;
        empty = remove_empty_lane(lane);
        if (!empty)
            refresh_ready(lane);
    }
    dispose(empty);
    auto* file = request.file;
    auto* space = request.space;
    WaitLink* waiters;
    {
        LockedIrq guard(queue_lock);
        owner.aio_active_files.remove(request.by_file);
        request.result = result;
        request.state = RequestState::complete;
        // Collection may free the request immediately. Transfer its list
        // head under the lock; a concurrent timeout can still unlink safely.
        waiters = request.waiters;
        if (waiters)
            waiters->back = &waiters;
    }
    for (;;) {
        LockedIrq guard(queue_lock);
        if (!waiters)
            break;
        auto& link = *waiters;
        unsubscribe(link);
        notify(*link.observer, result < 0);
    }
    vfs::put(file);
    release_space(*space);
    if (!deliver)
        drop_prepared_signal(notice);
    else if (callback)
        publish_callback(owner, notice);
    else if (notice)
        publish_signal(owner, notice);
    if (group) {
        {
            LockedIrq guard(queue_lock);
            group->deliver &= deliver;
            if (--group->remaining)
                group = nullptr;
        }
        if (group) {
            if (!group->deliver)
                drop_prepared_signal(group->notice);
            else if (group->callback)
                publish_callback(owner, group->notice);
            else
                publish_signal(owner, group->notice);
            dispose(group);
        }
    }
    {
        LockedIrq guard(queue_lock);
        if (!--owner.aio_active) {
            __atomic_store_n(&owner.aio_drained, true, __ATOMIC_RELEASE);
            owner.aio_drain.wake_one();
        }
    }
}

long execute(Request& request) {
    auto& spec = request.spec;
    auto& file = *request.file;
    if (spec.operation == TU_AIO_SYNC || spec.operation == TU_AIO_DATASYNC)
        return vfs::sync(file, spec.operation == TU_AIO_SYNC ? vfs::SyncIntent::full
                                                             : vfs::SyncIntent::data);
    Buffer buffer{*request.space, spec.buffer};
    vfs::Transfer transfer{&buffer, Buffer::out, Buffer::in};
    transfer.file_size.ceiling = request.write_ceiling;
    const auto result = request.append ? vfs::append_positioned(file, transfer, spec.length)
                                       : vfs::positioned(file, transfer, spec.length, spec.offset,
                                                         spec.operation == TU_AIO_WRITE);
    if (transfer.file_size.exceeded)
        post_signal(request.owner, TU_SIGXFSZ, {TU_SIGXFSZ, TU_SI_KERNEL, 0, 0, 0});
    return result;
}

bool start_worker(bool required);

void worker(void*) {
    for (;;) {
        Request* request = nullptr;
        Revision revision{work_revision, 0};
        {
            LockedIrq guard(queue_lock);
            revision.captured = __atomic_load_n(&work_revision, __ATOMIC_RELAXED);
            if (auto* lane = ready_first) {
                unlink_ready(*lane); // Requeue at the tail for cross-description fairness.
                request = lane->first;
                unlink_pending(*request);
                request->state = RequestState::running;
                ++workers_busy;
                ++lane->running;
                lane->exclusive = request->fence;
                refresh_ready(*lane);
            }
        }
        if (request) {
            start_worker(false);
            finish(*request, execute(*request), true);
        } else
            work.wait(Revision::changed, &revision);
    }
}

bool start_worker(bool required) {
    const auto observed = __atomic_load_n(&worker_count, __ATOMIC_ACQUIRE);
    if (required ? observed != 0 : observed >= smp::online_count())
        return true;
    if (required ? !worker_gate.lock() : !worker_gate.try_lock())
        return false;
    const unsigned count = __atomic_load_n(&worker_count, __ATOMIC_RELAXED);
    bool spawn = required && !count;
    if (!required && count < smp::online_count()) {
        LockedIrq guard(queue_lock);
        spawn = ready_first && workers_busy + pending_count > count;
    }
    if (spawn)
        if (auto* thread = thread::create(worker, nullptr)) {
            thread::release(*thread);
            __atomic_store_n(&worker_count, count + 1, __ATOMIC_RELEASE);
        }
    worker_gate.unlock();
    return __atomic_load_n(&worker_count, __ATOMIC_ACQUIRE) != 0;
}

long prepare_notice(Process& process, const tunix_sigevent& event, QueuedSignal*& record) {
    switch (event.notify) {
    case TU_SIGEV_NONE:
        return 0;
    case TU_SIGEV_THREAD:
        if (event.signo || !callback_token(event.value))
            return -TU_EINVAL;
        record = prepare_callback(process, event.value);
        break;
    case TU_SIGEV_SIGNAL: {
        if (event.signo < 1 || event.signo > TU_SIGRTMAX)
            return -TU_EINVAL;
        const tunix_siginfo_v2 info{{event.signo, -4, 0, 0, {event.value}}, 0, 0}; // SI_ASYNCIO
        record = prepare_signal(process, info);
        break;
    }
    default:
        return -TU_EINVAL;
    }
    return record ? 0 : -TU_EAGAIN;
}

void discard_prepared(Request* request) {
    while (request) {
        auto* next = request->next;
        Lane* empty = nullptr;
        if (request->lane) {
            LockedIrq guard(queue_lock);
            --request->lane->preparing;
            empty = remove_empty_lane(*request->lane);
        }
        dispose(empty);
        vfs::put(request->file);
        drop_prepared_signal(request->notice);
        dispose(request);
        request = next;
    }
}

long prepare_request(Process& process, const tunix_aio_request& spec, Request*& request) {
    if (!spec.key || spec.operation > TU_AIO_DATASYNC || spec.length > INT64_MAX)
        return -TU_EINVAL;
    const bool io = spec.operation <= TU_AIO_WRITE;
    const bool writing = spec.operation == TU_AIO_WRITE;
    const auto rights =
        io ? TU_RIGHT_SEEK | (writing ? TU_RIGHT_WRITE : TU_RIGHT_READ) : TU_RIGHT_SYNC;
    vfs::Descriptor description{};
    if (const auto error = vfs::pin_description(*process.files, spec.fd, rights, description))
        return error;
    auto& file = *description.file;

    struct FilePin {
        vfs::File* file;

        ~FilePin() {
            vfs::put(file);
        }
    } pin{&file};

    if (!file.node || (file.node->mode & TU_S_IFMT) != TU_S_IFREG)
        return -TU_ENOTSUP;
    const auto flags = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE);
    if ((flags & TU_O_ACCMODE) == (io && !writing ? TU_O_WRONLY : TU_O_RDONLY))
        return -TU_EBADF;
    const bool append = writing && (flags & TU_O_APPEND);
    if (io && !append && spec.offset < 0)
        return -TU_EINVAL;
    if (io && spec.length && !valid_range(spec.buffer, spec.length))
        return -TU_EFAULT;

    request = allocate<Request>(process, spec);
    if (!request)
        return -TU_EAGAIN;
    request->file = pin.file;
    pin.file = nullptr;
    request->lane = prepare_lane(file);
    if (!request->lane)
        return -TU_EAGAIN;
    request->fence = append || !io;
    request->append = append;
    if (writing)
        request->write_ceiling = file_size_limit(process);
    return prepare_notice(process, spec.completion, request->notice);
}

void publish_request(Request& request) {
    auto& process = request.owner;
    auto& file = *request.file;
    auto* lane = request.lane;
    --lane->preparing;
    request.space = process.space;
    retain_space(*request.space);
    request.next = nullptr;
    request.prev = lane->last;
    if (lane->last)
        lane->last->next = &request;
    else
        lane->first = &request;
    lane->last = &request;
    process.aio_active_files.insert(request.by_file, file_key(&file) | request.spec.key, &request);
    request.state = RequestState::queued;
    ++process.aio_active;
    __atomic_store_n(&process.aio_drained, false, __ATOMIC_RELAXED);
    ++pending_count;
    refresh_ready(*lane);
}

long submit(Process& process, uintptr_t array, size_t count, uintptr_t notification) {
    if (count > INT32_MAX || (count && !valid_range(array, count * sizeof(tunix_aio_request))))
        return -TU_EFAULT;
    Group* group = nullptr;
    if (notification) {
        tunix_sigevent event{};
        if (!copy_from(*process.space, &event, notification, sizeof(event)))
            return -TU_EFAULT;
        if (event.notify != TU_SIGEV_NONE) {
            group = allocate<Group>();
            if (!group)
                return -TU_EAGAIN;
            group->callback = event.notify == TU_SIGEV_THREAD;
            if (const auto error = prepare_notice(process, event, group->notice)) {
                dispose(group);
                return error;
            }
        }
    }
    Request* first = nullptr;
    auto** tail = &first;
    long error = 0;
    for (size_t i = 0; i < count; ++i) {
        tunix_aio_request spec{};
        if (!copy_from(*process.space, &spec, array + i * sizeof(spec), sizeof(spec))) {
            error = -TU_EFAULT;
            break;
        }
        error = prepare_request(process, spec, *tail);
        if (error)
            break;
        (*tail)->group = group;
        tail = &(*tail)->next;
    }
    if (first && !error && !start_worker(true))
        error = -TU_EAGAIN;
    if (first && !error) {
        if (!process.aio_submit.lock())
            error = -TU_EINTR;
        else {
            // Reserve every result key before accepting the batch. No IRQ-off
            // critical section depends on the number of requests in the list.
            auto* next = first;
            if (__atomic_load_n(&process.dying, __ATOMIC_ACQUIRE))
                error = -TU_ESRCH;
            while (!error && next) {
                LockedIrq guard(queue_lock);
                if (!process.aio_requests.insert(next->index, next->spec.key, next))
                    error = -TU_EBUSY;
                else
                    next = next->next;
            }
            if (error) {
                for (auto* item = first; item != next; item = item->next) {
                    LockedIrq guard(queue_lock);
                    process.aio_requests.remove(item->index);
                }
            } else {
                if (group) {
                    group->remaining = count;
                    group = nullptr; // The last completion now owns the notice.
                }
                while (first) {
                    auto* item = first;
                    first = item->next;
                    LockedIrq guard(queue_lock);
                    publish_request(*item);
                }
            }
            process.aio_submit.unlock();
        }
    }
    discard_prepared(first);
    if (group) {
        auto* notice = group->notice;
        if (error)
            drop_prepared_signal(notice);
        else if (group->callback)
            publish_callback(process, notice);
        else
            publish_signal(process, notice);
        dispose(group);
    }
    if (!error && count)
        start_worker(false);
    return error;
}

long result(Process& process, uintptr_t key, bool collect) {
    Request* request;
    long value;
    {
        LockedIrq guard(queue_lock);
        auto* node = process.aio_requests.find(key);
        if (!node)
            return -TU_EINVAL;
        request = static_cast<Request*>(node->object);
        if (request->state == RequestState::preparing)
            return -TU_EINVAL;
        if (request->state != RequestState::complete)
            return collect ? -TU_EINVAL : TU_EINPROGRESS;
        value = request->result;
        if (!collect)
            return value < 0 ? -value : 0;
        process.aio_requests.remove(request->index);
    }
    dispose(request);
    return value;
}

long wait(Process& process, uintptr_t list, size_t count, uintptr_t timeout, bool all = false) {
    uint64_t deadline = UINT64_MAX;
    if (timeout) {
        tunix_timespec value{};
        if (!copy_from(*process.space, &value, timeout, sizeof(value)))
            return -TU_EFAULT;
        if (!wait_deadline(value, clock::now(), false, deadline))
            return -TU_EINVAL;
    }
    if (!count)
        return 0;
    if (count > INT_MAX || !valid_range(list, count * sizeof(uintptr_t)))
        return -TU_EFAULT;
    Observer observer(all);
    WaitLink inline_links[8]{};
    auto* links = inline_links;
    task_resource::Ticket charge;
    if (count > sizeof(inline_links) / sizeof(*links)) {
        const auto bytes = count * sizeof(WaitLink);
        if (task_resource::reserve(charge, task_resource::Kind::metadata,
                                   task_resource::Origin::user,
                                   bytes) != task_resource::Error::none)
            return -TU_EAGAIN;
        links = static_cast<WaitLink*>(memory::allocate(bytes, alignof(WaitLink)));
        if (!links)
            return -TU_EAGAIN;
        charge.commit();
    }
    size_t linked = 0;
    long error = 0;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t key;
        if (!copy_from(*process.space, &key, list + i * sizeof(key), sizeof(key))) {
            error = -TU_EFAULT;
            break;
        }
        if (!key)
            continue;
        LockedIrq guard(queue_lock);
        auto* node = process.aio_requests.find(key);
        auto* request = node ? static_cast<Request*>(node->object) : nullptr;
        if (!request || request->state == RequestState::preparing) {
            error = -TU_EINVAL;
            break;
        }
        if (request->state != RequestState::complete) {
            auto* link = new (&links[linked++]) WaitLink;
            subscribe(*link, request->waiters, observer);
        } else if (all)
            observer.failed |= request->result < 0;
        else {
            __atomic_store_n(&observer.ready, true, __ATOMIC_RELEASE);
            break;
        }
    }
    if (!error) {
        {
            LockedIrq guard(queue_lock);
            if (!--observer.remaining)
                __atomic_store_n(&observer.ready, true, __ATOMIC_RELEASE);
        }
        InterruptWait interruptible(observer.queue);
        auto ready = [](void* context) {
            return __atomic_load_n(&static_cast<Observer*>(context)->ready, __ATOMIC_ACQUIRE);
        };
        switch (observer.queue.wait(ready, &observer, deadline, true)) {
        case thread::WaitResult::ready:
            break;
        case thread::WaitResult::timed_out:
            error = -TU_EAGAIN;
            break;
        case thread::WaitResult::interrupted:
            error = -TU_EINTR;
            break;
        default:
            error = -TU_EINVAL;
            break;
        }
    }
    while (linked) {
        LockedIrq guard(queue_lock);
        unsubscribe(links[--linked]);
    }
    if (links != inline_links)
        memory::deallocate(links);
    return !error && all && observer.failed ? -TU_EIO : error;
}

long cancel(Process& process, int fd, uintptr_t key) {
    vfs::File* file = nullptr;
    if (const auto error = vfs::get(*process.files, fd, 0, file))
        return error;
    const auto prefix = file_key(file);
    bool running = false, canceled = false;
    auto cursor = prefix | key;
    for (;;) {
        Request* request = nullptr;
        {
            LockedIrq guard(queue_lock);
            auto* node = key ? process.aio_active_files.find(cursor)
                             : process.aio_active_files.lower_bound(cursor);
            if (!node || (node->key >> 64) != (prefix >> 64))
                break;
            request = static_cast<Request*>(node->object);
            const auto next = node->key + 1;
            if (request->state != RequestState::queued) {
                running = true;
                request = nullptr;
            } else {
                unlink_pending(*request);
                request->state = RequestState::running; // Reserve cancellation through finish().
                ++request->lane->canceling;
                refresh_ready(*request->lane);
            }
            cursor = next;
        }
        if (request) {
            finish(*request, -TU_ECANCELED, false);
            canceled = true;
        }
        if (key)
            break;
    }
    vfs::put(file);
    return running ? TU_AIO_NOTCANCELED : canceled ? TU_AIO_CANCELED : TU_AIO_ALLDONE;
}
}

long aio_syscall(uint64_t operation, uint64_t a, uint64_t b, uint64_t c) {
    auto& process = *current_task()->process;
    switch (operation) {
    case TU_AIO_SUBMIT:
        return submit(process, a, b, c);
    case TU_AIO_ERROR:
        return !b && !c ? result(process, a, false) : -TU_EINVAL;
    case TU_AIO_RETURN:
        return !b && !c ? result(process, a, true) : -TU_EINVAL;
    case TU_AIO_WAIT:
        return wait(process, a, b, c);
    case TU_AIO_WAIT_ALL:
        return !c ? wait(process, a, b, 0, true) : -TU_EINVAL;
    case TU_AIO_CANCEL:
        return !c && a <= INT32_MAX ? cancel(process, int(a), b) : -TU_EBADF;
    default:
        return -TU_EINVAL;
    }
}

void retire_aio(Process& process) {
    // Exec has quiesced siblings; the exit reaper owns the last task. No new
    // submitters are possible, and these are the only image retirement paths.
    for (;;) {
        Request* request = nullptr;
        {
            LockedIrq guard(queue_lock);
            if (!process.aio_active)
                break;
            for (auto* node = process.aio_active_files.lower_bound(0); node;
                 node = process.aio_active_files.lower_bound(node->key + 1)) {
                auto* value = static_cast<Request*>(node->object);
                if (value->state == RequestState::queued) {
                    request = value;
                    unlink_pending(*request);
                    request->state = RequestState::running;
                    ++request->lane->canceling;
                    refresh_ready(*request->lane);
                    break;
                }
            }
        }
        if (request)
            finish(*request, -TU_ECANCELED, false, false);
        else
            process.aio_drain.wait(
                [](void* context) {
                    return __atomic_load_n(&static_cast<Process*>(context)->aio_drained,
                                           __ATOMIC_ACQUIRE);
                },
                &process);
    }
    while (auto* node = process.aio_requests.lower_bound(0)) {
        auto* request = static_cast<Request*>(node->object);
        process.aio_requests.remove(*node);
        dispose(request);
    }
}
}
