#include <kernel/poll.hpp>
#include <kernel/heap.hpp>
#include <kernel/clock.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
void PollSource::subscribe(PollLink& link) {
    LockedIrq guard(lock_);
    link.next = head_;
    head_ = &link;
}

void PollSource::unsubscribe(PollLink& link) {
    LockedIrq guard(lock_);
    auto** current = &head_;
    while (*current && *current != &link)
        current = &(*current)->next;
    if (*current)
        *current = link.next;
}

void PollSource::notify() {
    LockedIrq guard(lock_);
    for (auto* link = head_; link; link = link->next)
        link->waiter->notify();
}

namespace {
long wait_descriptors(tunix_pollfd* descriptors, unsigned count, uint64_t deadline,
                      bool selection = false) {
    if (count > vfs::max_descriptors)
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;

    struct Entry {
        tunix_pollfd descriptor{};
        vfs::File* file = nullptr;
        PollSource* source = nullptr;
        PollLink link;
    };

    auto* entries =
        count ? static_cast<Entry*>(memory::allocate(sizeof(Entry) * count, alignof(Entry)))
              : nullptr;
    if (count && !entries)
        return -TU_ENOMEM;
    for (unsigned i = 0; i < count; ++i)
        new (entries + i) Entry{};
    PollWait event;
    long result = 0;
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
            if (entry.source)
                entry.source->subscribe(entry.link);
        }
    }
    if (!result) {
        user::InterruptWait registration(event.queue);
        for (;;) {
            (void)__atomic_exchange_n(&event.pending, false, __ATOMIC_ACQUIRE);
            result = 0;
            for (unsigned i = 0; i < count; ++i) {
                auto& entry = entries[i];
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
            if (result || deadline <= clock::now())
                break;
            const auto waited = event.queue.wait(
                [](void* p) {
                    return __atomic_load_n(&static_cast<PollWait*>(p)->pending, __ATOMIC_ACQUIRE);
                },
                &event, deadline, true);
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
    if (result >= 0)
        for (unsigned i = 0; i < count; ++i)
            descriptors[i].revents = entries[i].descriptor.revents;
    // Unsubscribe before dropping pins or destroying the stack wait object.
    for (unsigned i = 0; i < count; ++i) {
        if (entries[i].source)
            entries[i].source->unsubscribe(entries[i].link);
        vfs::put(entries[i].file);
    }
    memory::deallocate(entries);
    return result;
}

uint64_t after(uint64_t duration) {
    const auto now = clock::now();
    return duration >= UINT64_MAX - now ? UINT64_MAX - 1 : now + duration;
}
}

long poll(uintptr_t address, uint64_t count, int timeout) {
    if (count > vfs::max_descriptors)
        return -TU_EINVAL;
    auto& space = *user::current_task()->process->space;
    tunix_pollfd descriptors[vfs::max_descriptors];
    const auto deadline = timeout < 0 ? UINT64_MAX : after(uint64_t(timeout) * 1000000);
    if (count && !user::copy_from(space, descriptors, address, count * sizeof(tunix_pollfd)))
        return -TU_EFAULT;
    const auto result = wait_descriptors(descriptors, unsigned(count), deadline);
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

long select(int count, uintptr_t reads, uintptr_t writes, uintptr_t exceptions, uintptr_t time) {
    if (count < 0 || unsigned(count) > vfs::max_descriptors)
        return -TU_EINVAL;
    auto& space = *user::current_task()->process->space;
    uint64_t deadline = UINT64_MAX;
    if (time) {
        tunix_timeval timeout;
        if (!user::copy_from(space, &timeout, time, sizeof(timeout)))
            return -TU_EFAULT;
        if (timeout.tv_sec < 0 || timeout.tv_usec < 0 || timeout.tv_usec >= 1000000 ||
            uint64_t(timeout.tv_sec) > (UINT64_MAX - uint64_t(timeout.tv_usec) * 1000) / 1000000000)
            return -TU_EINVAL;
        deadline = after(uint64_t(timeout.tv_sec) * 1000000000 + uint64_t(timeout.tv_usec) * 1000);
    }
    // Only words covering nfds are accessed; bits at or above nfds are ignored.
    constexpr unsigned words = (vfs::max_descriptors + 63) / 64;
    uint64_t input[3][words]{}, output[3][words]{};
    const uintptr_t addresses[3]{reads, writes, exceptions};
    const size_t bytes = ((unsigned(count) + 63) / 64) * sizeof(uint64_t);
    for (unsigned set = 0; set < 3; ++set)
        if (addresses[set] && bytes && !user::copy_from(space, input[set], addresses[set], bytes))
            return -TU_EFAULT;
    tunix_pollfd descriptors[vfs::max_descriptors];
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
    const auto result = wait_descriptors(descriptors, used, deadline, true);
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
    // POSIX permits leaving timeval unchanged. No signal-mask swap is provided
    // by select; pselect needs a separate atomic admission contract.
    return ready;
}
}
