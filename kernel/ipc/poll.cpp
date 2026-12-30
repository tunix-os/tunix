// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/poll.hpp>
#include <kernel/heap.hpp>
#include <kernel/clock.hpp>
#include <kernel/futex_wait.hpp>
#include <kernel/owned_array.hpp>
#include <tunix/event.h>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
void PollSource::adjust_interest(unsigned before, unsigned after) {
    if (readable_ == writable_)
        return; // Undirected counters track subscription lifetime.
    auto update = [=](uint32_t* counter, unsigned mask) {
        if (counter && ((before ^ after) & mask)) {
            if (after & mask)
                __atomic_add_fetch(counter, 1u, __ATOMIC_SEQ_CST);
            else
                __atomic_sub_fetch(counter, 1u, __ATOMIC_RELEASE);
        }
    };
    update(readable_, TU_POLLIN);
    update(writable_, TU_POLLOUT);
}

void PollSource::waiter_counters(uint32_t* readable, uint32_t* writable) {
    LockedIrq guard(lock_);
    uint32_t count = 0;
    for (auto* link = head_; link; link = link->next) {
        ++count;
        adjust_interest(link->interest, 0);
    }
    if (readable_ && readable_ == writable_)
        __atomic_sub_fetch(readable_, count, __ATOMIC_RELEASE);
    readable_ = readable;
    writable_ = writable;
    if (readable_ && readable_ == writable_)
        __atomic_add_fetch(readable_, count, __ATOMIC_SEQ_CST);
    else
        for (auto* link = head_; link; link = link->next)
            adjust_interest(0, link->interest);
}

void PollSource::interest(PollLink& link, unsigned events) {
    LockedIrq guard(lock_);
    if (link.source != this)
        debug::panic("poll", "update on unregistered link");
    adjust_interest(link.interest, events);
    link.interest = events;
}

void PollSource::subscribe(PollLink& link) {
    LockedIrq guard(lock_);
    if (link.source)
        debug::panic("poll", "link registered twice");
    if (readable_ && readable_ == writable_)
        __atomic_add_fetch(readable_, 1u, __ATOMIC_SEQ_CST);
    else
        adjust_interest(0, link.interest);
    link.source = this;
    link.previous = &head_;
    link.next = head_;
    if (head_)
        head_->previous = &link.next;
    head_ = &link;
}

void PollSource::unsubscribe(PollLink& link) {
    LockedIrq guard(lock_);
    if (link.source != this)
        return;
    *link.previous = link.next;
    if (link.next)
        link.next->previous = link.previous;
    link.previous = nullptr;
    link.next = nullptr;
    link.source = nullptr;
    if (readable_ && readable_ == writable_)
        __atomic_sub_fetch(readable_, 1u, __ATOMIC_RELEASE);
    else
        adjust_interest(link.interest, 0);
}

void PollSource::notify(thread::WakePlacement placement, unsigned transition) {
    LockedIrq guard(lock_);
    for (auto* link = head_; link; link = link->next) {
        if (transition && !(transition & link->interest))
            continue;
        if (link->relay)
            link->relay->notify(placement, transition);
        else if (link->callback) {
            // A queued persistent hint covers any further changes until
            // collect() arms the subscription and samples actual readiness.
            adjust_interest(link->interest, 0);
            link->interest = 0;
            link->callback(link->context, placement);
        } else {
            // A transient poller is going to recheck ALL its descriptors.
            // Disarm this source before waking it, so a burst arriving
            // before it runs does not pay one kernel entry per message.
            if (readable_ != writable_) {
                adjust_interest(link->interest, 0);
                __atomic_store_n(&link->interest, 0u, __ATOMIC_RELEASE);
            }
            link->waiter->notify(placement);
        }
    }
}

namespace {
// Small waits stay allocation-free here; large descriptor snapshots must not
// consume the kernel stack merely because the process grew its FD table.
struct PollBuffer {
    tunix_pollfd local[32]{};
    tunix_pollfd* data;

    explicit PollBuffer(unsigned count)
        : data(count <= 32
                   ? local
                   : static_cast<tunix_pollfd*>(memory::allocate(count * sizeof(tunix_pollfd)))) {}

    ~PollBuffer() {
        if (data != local)
            memory::deallocate(data);
    }
};

struct EventSubscription {
    user::FutexKey key{};
    user::FutexWaiter waiter{};

    ~EventSubscription() {
        user::release_futex_key(key);
    }
};

// Only extended diagnostic requests read the calling thread's scheduled clock.
struct WaitCost {
    uint64_t calibration{}, start{}, subscribed{}, retiring{}, retired{};

    static uint64_t now() {
        uint64_t wall, cpu;
        void** context;
        return thread::profile_sample(wall, cpu, context) ? cpu : 0;
    }
};

long wait_descriptors(tunix_pollfd* descriptors, unsigned count, uint64_t deadline,
                      bool selection = false, EventSubscription* subscriptions = nullptr,
                      unsigned event_count = 0, uint64_t* event_ready = nullptr, uintptr_t mask = 0,
                      bool* parked = nullptr, WaitCost* cost = nullptr) {
    if (count > vfs::max_descriptors)
        return -TU_EINVAL;
    long result = 0;
    if (auto error = user::signal_wait_mask(mask))
        return error;

    struct MaskLease {
        long& result;
        bool active;

        ~MaskLease() {
            if (active)
                user::signal_wait_restore(result == -TU_EINTR);
        }
    } mask_lease{result, mask != 0};

    auto& process = *user::current_task()->process;

    struct Entry {
        tunix_pollfd descriptor{};
        vfs::File* file = nullptr;
        PollSource* source = nullptr;
        PollLink link;
    };

    // An explicit immediate descriptor poll cannot sleep. Sample each pinned
    // file directly; no registration, waiter teardown or entry array is needed.
    if (!deadline && !selection && !subscriptions) {
        for (unsigned i = 0; i < count; ++i) {
            auto& item = descriptors[i];
            item.revents = 0;
            if (item.fd < 0)
                continue;
            vfs::File* file = nullptr;
            const auto error = vfs::get(*process.files, item.fd, TU_RIGHT_POLL, file);
            if (error == -TU_EBADF)
                item.revents = TU_POLLNVAL;
            else if (error) {
                result = error;
                break;
            } else {
                item.revents = vfs::ready(*file) &
                               (uint16_t(item.events) | TU_POLLERR | TU_POLLHUP | TU_POLLNVAL);
                vfs::put(file);
            }
            result += item.revents != 0;
        }
        return result;
    }
    // Network owners commonly watch one NIC control descriptor. Keep that
    // subscription local; a larger set still allocates exactly what it needs.
    Entry local;
    OwnedArray<Entry> overflow;
    if (count > 1 && !overflow.allocate(count))
        return -TU_ENOMEM;
    auto* entries = count > 1 ? overflow.data : &local;
    PollWait event;
    for (unsigned i = 0; i < event_count; ++i) {
        auto& subscription = subscriptions[i];
        subscription.waiter.key = &subscription.key;
        subscription.waiter.owner = user::current_task()->thread;
        subscription.waiter.poll = &event;
        user::futex_subscribe(subscription.waiter);
    }
    for (unsigned i = 0; i < count; ++i) {
        auto& entry = entries[i];
        entry.descriptor = descriptors[i];
        entry.descriptor.revents = 0;
        if (entry.descriptor.fd < 0)
            continue;
        const auto error = vfs::get(*process.files, entry.descriptor.fd, TU_RIGHT_POLL, entry.file);
        if (error == -TU_EBADF) {
            entry.descriptor.revents = TU_POLLNVAL;
            continue;
        }
        if (error) {
            result = error;
            break;
        }
        if (entry.file->operations->source) {
            entry.source = entry.file->operations->source(*entry.file);
            entry.link.waiter = &event;
            entry.link.interest = uint16_t(entry.descriptor.events);
            if (entry.source)
                entry.source->subscribe(entry.link);
        }
    }
    if (cost)
        cost->subscribed = WaitCost::now();
    if (!result) {
        user::InterruptWait registration(event.queue);
        for (;;) {
            const bool retry = __atomic_exchange_n(&event.pending, false, __ATOMIC_ACQUIRE);
            result = 0;
            for (unsigned i = 0; i < count; ++i) {
                auto& entry = entries[i];
                // Re-arm before sampling. A racing notify either sets pending
                // again, or its publication is visible to the readiness check.
                if (retry && entry.source && entry.descriptor.events &&
                    !__atomic_load_n(&entry.link.interest, __ATOMIC_ACQUIRE))
                    entry.source->interest(entry.link, uint16_t(entry.descriptor.events));
                if (entry.file)
                    entry.descriptor.revents = int16_t(
                        vfs::ready(*entry.file) & (unsigned(uint16_t(entry.descriptor.events)) |
                                                   TU_POLLERR | TU_POLLHUP | TU_POLLNVAL));
                unsigned relevant = ~0u;
                if (selection) {
                    const auto events = entry.descriptor.events;
                    relevant = TU_POLLNVAL | (events & TU_POLLPRI);
                    if (events & TU_POLLIN)
                        relevant |= TU_POLLIN | TU_POLLHUP | TU_POLLERR;
                    if (events & TU_POLLOUT)
                        relevant |= TU_POLLOUT | TU_POLLERR;
                }
                result += (entry.descriptor.revents & relevant) != 0;
            }
            for (unsigned i = 0; i < (event_count + 63) / 64; ++i)
                event_ready[i] = 0;
            bool changed = false;
            for (unsigned i = 0; i < event_count; ++i) {
                const auto& subscription = subscriptions[i];
                uint64_t observed;
                if (!user::load_futex_word(subscription.key, observed)) {
                    result = -TU_EFAULT;
                    break;
                }
                if (observed != subscription.waiter.expected ||
                    __atomic_load_n(&subscription.waiter.notified, __ATOMIC_ACQUIRE)) {
                    event_ready[i / 64] |= uint64_t(1) << (i % 64);
                    changed = true;
                }
            }
            if (result || changed || deadline <= clock::now())
                break;

            struct Condition {
                PollWait& event;
                EventSubscription* subscriptions;
                unsigned count;
            } condition{event, subscriptions, event_count};

            const auto waited = event.queue.wait(
                [](void* p) {
                    const auto& c = *static_cast<Condition*>(p);
                    if (__atomic_load_n(&c.event.pending, __ATOMIC_ACQUIRE))
                        return true;
                    // Every key remains pinned. Recheck each predicate at the
                    // final park boundary without a VM lookup or peer callback.
                    for (unsigned i = 0; i < c.count; ++i) {
                        const auto& subscription = c.subscriptions[i].waiter;
                        uint64_t observed;
                        if (__atomic_load_n(&subscription.notified, __ATOMIC_ACQUIRE) ||
                            !user::load_futex_word(*subscription.key, observed) ||
                            observed != subscription.expected)
                            return true;
                    }
                    return false;
                },
                &condition, deadline, true, parked);
            if (waited == thread::WaitResult::interrupted) {
                result = -TU_EINTR;
                break;
            }
            if (waited == thread::WaitResult::timed_out)
                break;
            if (waited != thread::WaitResult::ready) {
                result = -TU_EINVAL;
                break;
            }
        }
    }
    if (cost)
        cost->retiring = WaitCost::now();
    for (unsigned i = 0; i < event_count; ++i) {
        auto& subscription = subscriptions[i].waiter;
        user::futex_unsubscribe(subscription);
        if (subscription.invalid && !subscription.notified)
            result = -TU_EFAULT;
        if (result >= 0 && subscription.notified)
            event_ready[i / 64] |= uint64_t(1) << (i % 64);
    }
    if (result >= 0)
        for (unsigned i = 0; i < count; ++i)
            descriptors[i].revents = entries[i].descriptor.revents;
    // Unsubscribe before dropping pins or destroying the stack wait object.
    for (unsigned i = 0; i < count; ++i) {
        if (entries[i].source)
            entries[i].source->unsubscribe(entries[i].link);
        vfs::put(entries[i].file);
    }
    overflow.reset();
    if (cost)
        cost->retired = WaitCost::now();
    return result;
}

uint64_t after(uint64_t duration) {
    const auto now = clock::now();
    return duration >= UINT64_MAX - now ? UINT64_MAX - 1 : now + duration;
}
}

static long poll_until(uintptr_t address, uint64_t count, uint64_t deadline, uintptr_t mask) {
    auto& process = *user::current_task()->process;
    if (count > user::descriptor_limit(*process.files))
        return -TU_EINVAL;
    auto& space = *process.space;
    PollBuffer storage{unsigned(count)};
    auto* descriptors = storage.data;
    if (!descriptors)
        return -TU_ENOMEM;
    if (count && !user::copy_from(space, descriptors, address, count * sizeof(tunix_pollfd)))
        return -TU_EFAULT;
    const auto result =
        wait_descriptors(descriptors, unsigned(count), deadline, false, nullptr, 0, nullptr, mask);
    if (result >= 0)
        for (unsigned i = 0; i < count; ++i) {
            const auto offset = i * sizeof(tunix_pollfd) + offsetof(tunix_pollfd, revents);
            if (address > UINTPTR_MAX - offset ||
                !user::copy_to(space, address + offset, &descriptors[i].revents,
                               sizeof(descriptors[i].revents)))
                return -TU_EFAULT;
        }
    return result;
}

long poll(uintptr_t address, uint64_t count, int timeout) {
    return poll_until(address, count,
                      timeout < 0    ? UINT64_MAX
                      : timeout == 0 ? 0
                                     : after(uint64_t(timeout) * 1000000),
                      0);
}

long poll_deadline(uintptr_t time, uint64_t& deadline) {
    deadline = UINT64_MAX;
    if (time) {
        tunix_timespec timeout;
        if (!user::copy_from(*user::current_task()->process->space, &timeout, time,
                             sizeof(timeout)))
            return -TU_EFAULT;
        if (timeout.tv_sec < 0 || timeout.tv_nsec < 0 || timeout.tv_nsec >= 1000000000)
            return -TU_EINVAL;
        deadline = !timeout.tv_sec && !timeout.tv_nsec
                       ? 0
                       : after(uint64_t(timeout.tv_sec) >
                                       (UINT64_MAX - uint64_t(timeout.tv_nsec)) / 1000000000
                                   ? UINT64_MAX
                                   : uint64_t(timeout.tv_sec) * 1000000000 + timeout.tv_nsec);
    }
    return 0;
}

long ppoll(uintptr_t address, uint64_t count, uintptr_t time, uintptr_t mask) {
    uint64_t deadline;
    if (auto error = poll_deadline(time, deadline))
        return error;
    return poll_until(address, count, deadline, mask);
}

long event_wait(uintptr_t address) {
    static_assert(TUNIX_EVENT_MAX_FDS == vfs::max_descriptors);
    static_assert(offsetof(tunix_event_wait_vector, ready_words) ==
                  offsetof(tunix_event_wait, event_ready));
    auto& process = *user::current_task()->process;
    auto& space = *process.space;
    tunix_event_wait request;
    if (!user::copy_from(space, &request, address, sizeof(request)))
        return -TU_EFAULT;
    const bool vector = request.version == 3;
    const bool measure =
        request.version >= 2 && request.bytes == sizeof(request) + sizeof(tunix_event_cost);
    const auto readiness = uint64_t(request.reserved) << 32 | request.event_ready;
    if ((!vector && request.version != 1 && request.version != 2) ||
        (!measure && request.bytes != sizeof(request)) ||
        (request.flags && (request.version == 1 || request.flags != TUNIX_EVENT_REPORT_PARK)) ||
        (vector ? !readiness : readiness != 0) ||
        request.count > user::descriptor_limit(*process.files))
        return -TU_EINVAL;

    WaitCost cost{};
    if (measure) {
        cost.calibration = WaitCost::now();
        cost.start = WaitCost::now();
    }
    unsigned words = 1;
    tunix_event_spec local_specs[TUNIX_EVENT_MAX_WORDS];
    OwnedArray<tunix_event_spec> expanded_specs;
    auto* specs = local_specs;
    if (request.version == 1) {
        specs[0] = {request.event_address, request.expected};
    } else {
        const auto maximum = vector ? TUNIX_EVENT_VECTOR_MAX_WORDS : TUNIX_EVENT_MAX_WORDS;
        if (!request.expected || request.expected > maximum)
            return -TU_EINVAL;
        words = unsigned(request.expected);
        if (words > TUNIX_EVENT_MAX_WORDS) {
            if (!expanded_specs.allocate(words))
                return -TU_ENOMEM;
            specs = expanded_specs.data;
        }
        if (!user::copy_from(space, specs, request.event_address, words * sizeof(specs[0])))
            return -TU_EFAULT;
    }
    EventSubscription local[TUNIX_EVENT_MAX_WORDS];
    OwnedArray<EventSubscription> expanded;
    auto* subscriptions = local;
    if (words > TUNIX_EVENT_MAX_WORDS) {
        if (!expanded.allocate(words))
            return -TU_ENOMEM;
        subscriptions = expanded.data;
    }
    bool already_changed = false;
    for (unsigned i = 0; i < words; ++i) {
        if (specs[i].address & 7)
            return -TU_EINVAL;
        auto& subscription = subscriptions[i];
        uint64_t observed;
        if (!user::acquire_futex_key(space, specs[i].address, false, subscription.key, observed,
                                     true))
            return -TU_EFAULT;
        if (!subscription.key.object)
            return -TU_EINVAL; // Private memory is not a retained shared predicate.
        subscription.waiter.expected = specs[i].expected;
        already_changed |= observed != specs[i].expected;
    }
    PollBuffer storage(request.count);
    auto* descriptors = storage.data;
    if (!descriptors)
        return -TU_ENOMEM;
    if (request.count && !user::copy_from(space, descriptors, request.descriptors,
                                          request.count * sizeof(tunix_pollfd)))
        return -TU_EFAULT;
    uint64_t changed[(TUNIX_EVENT_VECTOR_MAX_WORDS + 63) / 64]{};
    bool parked = false;
    // A generation can advance between userspace arming and VM admission.
    // Recheck retained words before skipping subscriptions. A restored word
    // takes the ordinary subscribe/recheck path, so it can still safely park.
    bool immediate = request.deadline_ns == 0;
    if (already_changed || immediate) {
        for (unsigned i = 0; i < words; ++i) {
            uint64_t value;
            if (!user::load_futex_word(subscriptions[i].key, value))
                return -TU_EFAULT;
            if (value != specs[i].expected) {
                changed[i / 64] |= uint64_t(1) << (i % 64);
                immediate = true;
            }
        }
    }
    long result;
    if (immediate) {
        if (measure)
            cost.subscribed = WaitCost::now();
        result = wait_descriptors(descriptors, request.count, 0);
        if (measure) {
            cost.retiring = WaitCost::now();
            cost.retired = WaitCost::now();
        }
    } else {
        result = wait_descriptors(descriptors, request.count, request.deadline_ns, false,
                                  subscriptions, words, changed, 0,
                                  request.flags ? &parked : nullptr, measure ? &cost : nullptr);
    }
    if (result < 0)
        return result;
    for (unsigned i = 0; i < request.count; ++i) {
        const auto offset = i * sizeof(tunix_pollfd) + offsetof(tunix_pollfd, revents);
        if (request.descriptors > UINTPTR_MAX - offset ||
            !user::copy_to(space, request.descriptors + offset, &descriptors[i].revents,
                           sizeof(descriptors[i].revents)))
            return -TU_EFAULT;
    }
    if (measure) {
        tunix_event_cost out{};
        if (cost.calibration && cost.start >= cost.calibration && cost.subscribed >= cost.start &&
            cost.retiring >= cost.subscribed && cost.retired >= cost.retiring)
            out = {1, cost.subscribed - cost.start, cost.retired - cost.retiring,
                   cost.start - cost.calibration};
        if (address > UINTPTR_MAX - sizeof(request) ||
            !user::copy_to(space, address + sizeof(request), &out, sizeof(out)))
            return -TU_EFAULT;
    }
    if (parked) {
        request.flags |= TUNIX_EVENT_PARKED;
        if (!user::copy_to(space, address + offsetof(tunix_event_wait, flags), &request.flags,
                           sizeof(request.flags)))
            return -TU_EFAULT;
    }
    if (vector)
        return user::copy_to(space, readiness, changed, ((words + 63) / 64) * sizeof(uint64_t))
                   ? result
                   : -TU_EFAULT;
    request.event_ready = uint32_t(changed[0]);
    return user::copy_to(space, address + offsetof(tunix_event_wait, event_ready),
                         &request.event_ready, sizeof(request.event_ready))
               ? result
               : -TU_EFAULT;
}

long select(int count, uintptr_t reads, uintptr_t writes, uintptr_t exceptions, uintptr_t time,
            bool precise, uintptr_t mask) {
    if (count < 0 || unsigned(count) > TU_FDSET_MAX)
        return -TU_EINVAL;
    auto& space = *user::current_task()->process->space;
    uint64_t deadline = UINT64_MAX;
    if (time) {
        tunix_timespec timeout; // timeval has the same two signed 64-bit fields.
        if (!user::copy_from(space, &timeout, time, sizeof(timeout)))
            return -TU_EFAULT;
        const uint64_t scale = precise ? 1 : 1000;
        const int64_t limit = precise ? 1000000000 : 1000000;
        if (timeout.tv_sec < 0 || timeout.tv_nsec < 0 || timeout.tv_nsec >= limit)
            return -TU_EINVAL;
        const auto fraction = uint64_t(timeout.tv_nsec) * scale;
        deadline = after(uint64_t(timeout.tv_sec) > (UINT64_MAX - fraction) / 1000000000
                             ? UINT64_MAX
                             : uint64_t(timeout.tv_sec) * 1000000000 + fraction);
    }
    // Only words covering nfds are accessed; bits at or above nfds are ignored.
    constexpr unsigned words = (TU_FDSET_MAX + 63) / 64;
    uint64_t input[3][words]{}, output[3][words]{};
    const uintptr_t addresses[3]{reads, writes, exceptions};
    const size_t bytes = ((unsigned(count) + 63) / 64) * sizeof(uint64_t);
    for (unsigned set = 0; set < 3; ++set)
        if (addresses[set] && bytes && !user::copy_from(space, input[set], addresses[set], bytes))
            return -TU_EFAULT;
    PollBuffer storage{unsigned(count)};
    auto* descriptors = storage.data;
    if (!descriptors)
        return -TU_ENOMEM;
    unsigned used = 0;
    for (int fd = 0; fd < count; ++fd) {
        unsigned events = 0;
        const uint64_t bit = 1ull << (fd % 64);
        if (input[0][fd / 64] & bit)
            events |= TU_POLLIN;
        if (input[1][fd / 64] & bit)
            events |= TU_POLLOUT;
        if (input[2][fd / 64] & bit)
            events |= TU_POLLPRI;
        if (events)
            descriptors[used++] = {fd, int16_t(events), 0};
    }
    const auto result =
        wait_descriptors(descriptors, used, deadline, true, nullptr, 0, nullptr, mask);
    if (result < 0)
        return result;
    long ready = 0;
    for (unsigned i = 0; i < used; ++i) {
        const auto& fd = descriptors[i];
        if (fd.revents & TU_POLLNVAL)
            return -TU_EBADF;
        const unsigned conditions[3]{TU_POLLIN | TU_POLLHUP | TU_POLLERR, TU_POLLOUT | TU_POLLERR,
                                     TU_POLLPRI};
        const uint64_t bit = 1ull << (fd.fd % 64);
        for (unsigned set = 0; set < 3; ++set)
            if ((input[set][fd.fd / 64] & bit) && (fd.revents & conditions[set])) {
                output[set][fd.fd / 64] |= bit;
                ++ready;
            }
    }
    for (unsigned set = 0; set < 3; ++set)
        if (addresses[set] && bytes && !user::copy_to(space, addresses[set], output[set], bytes))
            return -TU_EFAULT;
    // Both timeout structures remain unchanged; pselect requires this, and
    // POSIX permits it for select. The wait lease owns temporary-mask restoration.
    return ready;
}
}
