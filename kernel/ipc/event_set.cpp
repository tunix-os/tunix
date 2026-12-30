// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/event_set.hpp>
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/memory.hpp>
#include <kernel/object_index.hpp>
#include <kernel/poll.hpp>
#include <kernel/vfs.hpp>
#include <tunix/event.h>
#include <tunix/socket_options.h>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
struct EventDomain {
    unsigned refs = 1; // The table and each live event set own one.
    thread::Mutex lock;
    ObjectIndex by_descriptor;
};

namespace {
constexpr unsigned interests =
    TU_POLLIN | TU_POLLOUT | TU_POLLPRI | TU_POLLERR | TU_POLLHUP | TU_POLLRDHUP;
constexpr size_t budget_denominator = 256;
size_t wired_bytes;

bool charge(size_t bytes) {
    const size_t limit = memory::pages.managed_pages() * (4096 / budget_denominator);
    auto used = __atomic_load_n(&wired_bytes, __ATOMIC_RELAXED);
    do {
        if (used > limit || bytes > limit - used)
            return false;
    } while (!__atomic_compare_exchange_n(&wired_bytes, &used, used + bytes, true, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
    return true;
}

void uncharge(size_t bytes) {
    __atomic_sub_fetch(&wired_bytes, bytes, __ATOMIC_RELAXED);
}

template <class T> T* allocate() {
    if (!charge(sizeof(T)))
        return nullptr;
    auto* storage = memory::allocate(sizeof(T), alignof(T));
    if (!storage) {
        uncharge(sizeof(T));
        return nullptr;
    }
    return new (storage) T{};
}

template <class T> void free(T* value) {
    value->~T();
    memory::deallocate(value);
    uncharge(sizeof(T));
}

void put_domain(EventDomain* domain) {
    if (!__atomic_sub_fetch(&domain->refs, 1u, __ATOMIC_ACQ_REL))
        free(domain);
}

struct MutexGuard {
    thread::Mutex& mutex;

    explicit MutexGuard(thread::Mutex& mutex) : mutex(mutex) {
        if (!mutex.lock())
            debug::panic("event-set", "mutex outside thread context");
    }

    ~MutexGuard() {
        mutex.unlock();
    }
};

struct Watch;

struct EventSet {
    EventDomain* domain;
    uint64_t owner;
    ObjectIndex watches; // Per-set lookup by fd. Both indices use domain->lock.
    SpinLock ready_lock;
    Watch* head = nullptr;
    Watch* tail = nullptr;
    unsigned count = 0;
    uint64_t next_version = 1;
    uint64_t activity = 0; // Empty-to-ready hint only. No watch escapes ready_lock.
    thread::WaitQueue ready;
    PollSource events;
    bool closed = false;
};

struct Watch {
    ObjectNode descriptor_node, set_node;
    EventSet* set;
    vfs::File* file; // Borrowed until the exact descriptor's retirement hook.
    PollSource* source;
    PollLink link;
    tunix_ready_event event{};
    Watch* next = nullptr;
    Watch* previous = nullptr;
    bool queued = false;
    bool armed = true;
    uint64_t version = 0;
};

void dequeue(EventSet& set, Watch& watch) {
    if (!watch.queued)
        return;
    if (watch.previous)
        watch.previous->next = watch.next;
    else
        set.head = watch.next;
    if (watch.next)
        watch.next->previous = watch.previous;
    else
        set.tail = watch.previous;
    watch.queued = false;
    --set.count;
}

void notify(void* raw, thread::WakePlacement placement = thread::WakePlacement::ordinary) {
    auto& watch = *static_cast<Watch*>(raw);
    auto& set = *watch.set;
    bool wake = false;
    {
        LockedIrq guard(set.ready_lock);
        if (watch.armed && !watch.queued && !set.closed) {
            wake = !set.head;
            watch.next = nullptr;
            watch.previous = set.tail;
            if (set.tail)
                set.tail->next = &watch;
            else
                set.head = &watch;
            set.tail = &watch;
            watch.queued = true;
            ++set.count;
            if (wake) {
                // ready_lock serializes writers. The fast wait never
                // consumes a hint, and always rechecks the actual list.
                const auto seq = __atomic_load_n(&set.activity, __ATOMIC_RELAXED);
                __atomic_store_n(&set.activity, seq + 1, __ATOMIC_RELEASE);
            }
        }
    }
    if (wake) {
        set.ready.wake_all(placement);
        set.events.notify(placement);
    }
}

// Source unsubscription joins any callback before the watch is freed.
// No code holds ready_lock while entering a source or wait queue.
void remove(Watch& watch) {
    auto& set = *watch.set;
    watch.source->unsubscribe(watch.link);
    {
        LockedIrq guard(set.ready_lock);
        dequeue(set, watch);
    }
    set.watches.remove(watch.set_node);
    set.domain->by_descriptor.remove(watch.descriptor_node);
    free(&watch);
}

void close_set(vfs::File& file) {
    auto& set = *static_cast<EventSet*>(file.context);
    {
        LockedIrq guard(set.ready_lock);
        set.closed = true;
    }
    set.ready.wake_all();
    set.events.notify();
}

void release_set(vfs::File& file) {
    auto* set = static_cast<EventSet*>(file.context);
    {
        MutexGuard lock(set->domain->lock);
        while (auto* node = set->watches.lower_bound(0))
            remove(*static_cast<Watch*>(node->object));
    }
    put_domain(set->domain);
    free(set);
    uncharge(sizeof(vfs::File));
}

bool owns_set(const EventSet& set, const user::Process& process) {
    return set.owner == process.incarnation &&
           set.domain == __atomic_load_n(&process.files->event_domain, __ATOMIC_ACQUIRE);
}

unsigned set_ready(vfs::File& file) {
    auto& set = *static_cast<EventSet*>(file.context);
    auto* task = user::current_task();
    if (!task || !owns_set(set, *task->process))
        return TU_POLLNVAL;
    LockedIrq guard(set.ready_lock);
    if (set.closed)
        return TU_POLLHUP;
    // A candidate can lose readiness before collection. Only the event-set
    // wait consumes candidates and revalidates the watched file's state.
    return set.head ? TU_POLLIN : 0;
}

PollSource* set_source(vfs::File& file) {
    auto& set = *static_cast<EventSet*>(file.context);
    auto* task = user::current_task();
    return task && owns_set(set, *task->process) ? &set.events : nullptr;
}

const vfs::Operations operations{.read = nullptr,
                                 .write = nullptr,
                                 .ioctl = nullptr,
                                 .release = release_set,
                                 .ready = set_ready,
                                 .source = set_source,
                                 .stat = nullptr,
                                 .close_last = close_set,
                                 .mandatory_cloexec = true};

struct Pin {
    vfs::File* file = nullptr;

    ~Pin() {
        vfs::put(file);
    }
};

long get_set(vfs::Files& files, int fd, Pin& pin, EventSet*& set) {
    if (const auto error = vfs::get(files, fd, TU_RIGHT_IOCTL, pin.file))
        return error;
    if (pin.file->operations != &operations)
        return -TU_EINVAL;
    set = static_cast<EventSet*>(pin.file->context);
    if (!owns_set(*set, *user::current_task()->process))
        return -TU_EPERM;
    return 0;
}

unsigned __int128 index_key(unsigned fd, EventSet* set = nullptr) {
    return (static_cast<unsigned __int128>(fd) << 64) | reinterpret_cast<uintptr_t>(set);
}

void retire(EventDomain& domain, int fd) {
    MutexGuard lock(domain.lock);
    const auto key = fd < 0 ? 0 : index_key(unsigned(fd));
    while (auto* node = domain.by_descriptor.lower_bound(key)) {
        if (fd >= 0 && node->key >> 64 != unsigned(fd))
            break;
        remove(*static_cast<Watch*>(node->object));
    }
}

// Every selected watch is visited at most once. Return a level-triggered
// candidate to the tail, while stale readiness hints disappear on inspection.
struct Claim {
    unsigned descriptor;
    uint64_t version;
};

unsigned collect(EventSet& set, tunix_ready_event* output, Claim* claims, unsigned capacity) {
    MutexGuard lock(set.domain->lock);
    unsigned remaining;
    {
        LockedIrq guard(set.ready_lock);
        remaining = set.count;
    }
    unsigned written = 0;
    while (remaining-- && written < capacity) {
        Watch* watch;
        {
            LockedIrq guard(set.ready_lock);
            watch = set.head;
            if (!watch || set.closed)
                break;
            dequeue(set, *watch);
        }
        // Drop ready_lock before taking the source lock. The peer either
        // observes this arm after publishing, or we observe its publication.
        watch->source->interest(watch->link, watch->event.events);
        const unsigned ready =
            vfs::ready(*watch->file) & (watch->event.events | TU_POLLERR | TU_POLLHUP);
        if (ready) {
            auto& claim = claims[written];
            claim.version = 0;
            const unsigned delivery =
                watch->event.events & (TUNIX_EVENT_ONESHOT | TUNIX_EVENT_EDGE);
            if (delivery != TUNIX_EVENT_EDGE)
                watch->source->interest(watch->link, 0);
            if (delivery & TUNIX_EVENT_ONESHOT) {
                LockedIrq guard(set.ready_lock);
                dequeue(set, *watch); // The source may have queued a new hint.
                watch->armed = false;
            }
            if (delivery)
                claim = {unsigned(watch->set_node.key), watch->version};
            else
                notify(watch);
            output[written++] = {ready, 0, watch->event.token};
        }
    }
    return written;
}

void retry_claims(EventSet& set, const Claim* claims, unsigned count) {
    MutexGuard lock(set.domain->lock);
    for (unsigned i = 0; i < count; ++i) {
        if (!claims[i].version)
            continue;
        auto* node = set.watches.find(claims[i].descriptor);
        auto* watch = node ? static_cast<Watch*>(node->object) : nullptr;
        if (!watch || watch->version != claims[i].version)
            continue;
        {
            LockedIrq guard(set.ready_lock);
            watch->armed = true;
        }
        notify(watch);
    }
}
}

void event_set_retire(vfs::Files& files, int fd) {
    if (files.event_domain)
        retire(*files.event_domain, fd);
}

void event_table_release(vfs::Files& files) {
    if (auto* domain = files.event_domain) {
        retire(*domain, -1);
        put_domain(domain);
    }
}

long event_set_create(unsigned flags) {
    if (flags & ~TU_O_CLOEXEC)
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    auto& files = *process.files;
    auto* set = allocate<EventSet>();
    if (!set)
        return -TU_ENOMEM;
    auto* file = allocate<vfs::File>();
    if (!file) {
        free(set);
        return -TU_ENOMEM;
    }
    {
        MutexGuard lock(files.enrollment_gate);
        if (!files.event_domain)
            __atomic_store_n(&files.event_domain, allocate<EventDomain>(), __ATOMIC_RELEASE);
        if (!(set->domain = files.event_domain)) {
            free(file);
            free(set);
            return -TU_ENOMEM;
        }
        __atomic_add_fetch(&set->domain->refs, 1u, __ATOMIC_RELAXED);
    }
    set->owner = process.incarnation;
    file->context = set;
    file->operations = &operations;
    file->flags = TU_O_RDWR;
    vfs::Descriptor description{file, TU_RIGHT_IOCTL | TU_RIGHT_STAT | TU_RIGHT_POLL, true};
    vfs::Reservation slot;
    auto result = vfs::reserve_descriptors(files, 1, slot);
    if (!result) {
        result = slot.slots()[0];
        if (!vfs::commit_descriptors(files, slot, &description)) {
            vfs::cancel_descriptors(files, slot);
            result = -TU_EIO;
        }
    }
    vfs::put(file);
    return result;
}

namespace {
// Linux x86-64 epoll_event uses a packed 64-bit token. Keep registrations
// native and convert only at the syscall boundary. A batch always shrinks,
// so compaction cannot overwrite the next source entry or its retry claim.
struct [[gnu::packed]] LinuxEvent {
    uint32_t events;
    uint64_t token;
};

bool read_event(user::Space& space, uintptr_t address, tunix_ready_event& event) {
    if (space.abi != user::ExecutionAbi::linux_x86_64)
        return user::copy_from(space, &event, address, sizeof(event));
    LinuxEvent input;
    if (!user::copy_from(space, &input, address, sizeof(input)))
        return false;
    event = {input.events, 0, input.token};
    return true;
}

bool write_events(user::Space& space, uintptr_t address, tunix_ready_event* events,
                  unsigned count) {
    if (space.abi != user::ExecutionAbi::linux_x86_64)
        return user::copy_to(space, address, events, count * sizeof(*events));
    auto* bytes = reinterpret_cast<unsigned char*>(events);
    for (unsigned i = 0; i < count; ++i) {
        const LinuxEvent wire{events[i].events, events[i].token};
        __builtin_memcpy(bytes + i * sizeof(wire), &wire, sizeof(wire));
    }
    return user::copy_to(space, address, bytes, count * sizeof(LinuxEvent));
}
}

long event_set_control(int fd, unsigned operation, int source, uintptr_t address) {
    auto& process = *user::current_task()->process;
    auto& files = *process.files;
    if (operation < TUNIX_EVENT_ADD || operation > TUNIX_EVENT_DELETE)
        return -TU_EINVAL;
    tunix_ready_event event{};
    if (operation != TUNIX_EVENT_DELETE) {
        if (!read_event(*process.space, address, event))
            return -TU_EFAULT;
        if (event.events & ~(interests | TUNIX_EVENT_ONESHOT | TUNIX_EVENT_EDGE))
            return -TU_EINVAL;
    }
    Pin instance, target;
    MutexGuard enrollment(files.enrollment_gate);
    EventSet* set;
    if (const auto error = get_set(files, fd, instance, set))
        return error;
    if (instance.file->closing())
        return -TU_EBADF;
    if (const auto error = vfs::get(files, source, TU_RIGHT_POLL, target.file))
        return error;
    // Expose outer poll/select readiness without creating a recursive wake
    // graph between persistent sets.
    if (target.file->operations == &operations)
        return target.file == instance.file ? -TU_EINVAL : -TU_ENOTSUP;
    auto* poll_source =
        target.file->operations->source ? target.file->operations->source(*target.file) : nullptr;
    if (!poll_source)
        return -TU_EPERM;
    MutexGuard lock(set->domain->lock);
    auto* found = set->watches.find(unsigned(source));
    if (operation != TUNIX_EVENT_DELETE && !set->next_version)
        return -TU_EOVERFLOW;
    if (operation == TUNIX_EVENT_ADD) {
        if (found)
            return -TU_EEXIST;
        auto* watch = allocate<Watch>();
        if (!watch)
            return -TU_ENOMEM;
        watch->set = set;
        watch->file = target.file;
        watch->source = poll_source;
        watch->event = event;
        watch->version = set->next_version++;
        watch->link.callback = notify;
        watch->link.interest = 0; // ADD queues the initial readiness check.
        watch->link.context = watch;
        set->watches.insert(watch->set_node, unsigned(source), watch);
        set->domain->by_descriptor.insert(watch->descriptor_node, index_key(unsigned(source), set),
                                          watch);
        poll_source->subscribe(watch->link);
        notify(watch); // Check readiness after the callback has been installed.
        return 0;
    }
    if (!found)
        return -TU_ENOENT;
    auto& watch = *static_cast<Watch*>(found->object);
    if (operation == TUNIX_EVENT_DELETE)
        remove(watch);
    else {
        watch.event = event;
        watch.version = set->next_version++;
        {
            LockedIrq guard(set->ready_lock);
            watch.armed = true;
        }
        notify(&watch);
    }
    return 0;
}

long event_set_wait(int fd, uintptr_t output, int capacity, int timeout, uintptr_t mask) {
    const uint64_t deadline = timeout < 0 ? UINT64_MAX
                              : timeout   ? clock::now() + uint64_t(timeout) * 1000000
                                          : 0;
    return event_set_wait_until(fd, output, capacity, deadline, mask);
}

long event_set_wait_until(int fd, uintptr_t output, int capacity, uint64_t deadline,
                          uintptr_t mask) {
    auto& process = *user::current_task()->process;
    if (capacity <= 0)
        return -TU_EINVAL;
    if (unsigned(capacity) > vfs::max_descriptors)
        capacity = vfs::max_descriptors; // Each set has one registration per descriptor.
    Pin pin;
    EventSet* set;
    if (const auto error = get_set(*process.files, fd, pin, set))
        return error;

    struct Results {
        tunix_ready_event small[16];
        Claim small_claims[16];
        tunix_ready_event* entries = small;
        Claim* claims = small_claims;
        unsigned allocated = sizeof(small) / sizeof(*small);

        ~Results() {
            if (entries != small)
                memory::deallocate(entries);
        }

        void reserve(unsigned needed) {
            if (needed <= allocated)
                return;
            auto* storage = static_cast<tunix_ready_event*>(memory::allocate(
                needed * (sizeof(tunix_ready_event) + sizeof(Claim)), alignof(tunix_ready_event)));
            if (!storage)
                return; // Return a smaller batch under memory pressure.
            if (entries != small)
                memory::deallocate(entries);
            entries = storage;
            claims = reinterpret_cast<Claim*>(entries + needed);
            allocated = needed;
        }
    } results;

    if (auto error = user::signal_wait_mask(mask))
        return error;
    long result;
    {
        user::InterruptWait wait(set->ready);
        for (;;) {
            const auto previous = __atomic_load_n(&set->activity, __ATOMIC_ACQUIRE);
            unsigned candidates;
            {
                LockedIrq guard(set->ready_lock);
                candidates = set->count;
            }
            const auto desired = candidates < unsigned(capacity) ? candidates : unsigned(capacity);
            results.reserve(desired);
            const auto count =
                desired ? collect(*set, results.entries, results.claims,
                                  desired < results.allocated ? desired : results.allocated)
                        : 0;
            if (count) {
                result = write_events(*process.space, output, results.entries, count) ? long(count)
                                                                                      : -TU_EFAULT;
                if (result < 0)
                    retry_claims(*set, results.claims, count);
                break;
            }
            if (deadline == UINT64_MAX)
                thread::handoff(set->activity, previous);
            const auto waited = set->ready.wait(
                [](void* raw) {
                    auto& set = *static_cast<EventSet*>(raw);
                    LockedIrq guard(set.ready_lock);
                    return set.head || set.closed;
                },
                set, deadline, true);
            {
                LockedIrq guard(set->ready_lock);
                if (set->closed) {
                    result = -TU_EBADF;
                    break;
                }
            }
            if (waited != thread::WaitResult::ready) {
                result = waited == thread::WaitResult::timed_out     ? 0
                         : waited == thread::WaitResult::interrupted ? -TU_EINTR
                                                                     : -TU_EINVAL;
                break;
            }
        }
    }
    if (mask)
        user::signal_wait_restore(result == -TU_EINTR);
    return result;
}
}
