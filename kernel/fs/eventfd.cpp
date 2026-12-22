// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Semantics follow Linux fs/eventfd.c. A single scalar replaces a pipe and
// its byte queue for cross-thread GMainContext and cancellation wakeups.
#include <kernel/eventfd.hpp>
#include <kernel/heap.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/vfs.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::vfs {
namespace {
constexpr uint64_t maximum = UINT64_MAX - 1;

struct Counter {
    task_resource::Ticket charge;
    uint64_t value;
    bool semaphore;
    ipc::PollSource events;
    thread::WaitQueue readers, writers;

    uint64_t count() const {
        return __atomic_load_n(&value, __ATOMIC_ACQUIRE);
    }

    void close() {
        readers.wake_all();
        writers.wake_all();
        events.notify();
    }
};

Counter& counter(File& file) {
    return *static_cast<Counter*>(file.context);
}

struct Wait {
    File& file;
    bool write;
    uint64_t amount;

    static bool ready(void* opaque) {
        auto& w = *static_cast<Wait*>(opaque);
        const auto n = counter(w.file).count();
        return w.file.closing() || (w.write ? n <= maximum - w.amount : n != 0);
    }

    long park() {
        if (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK)
            return -TU_EAGAIN;
        auto& queue = write ? counter(file).writers : counter(file).readers;
        user::InterruptWait signal(queue);
        return queue.wait(ready, this, UINT64_MAX, true) == thread::WaitResult::interrupted
                   ? -TU_EINTR
                   : 0;
    }
};

// The successful CAS is the linearization point. A wakeup only asks a
// waiter to recheck the predicate, which also closes the registration race.
long read_counter(File& file, Transfer& transfer, size_t bytes) {
    if (bytes < sizeof(uint64_t))
        return -TU_EINVAL;
    auto& c = counter(file);
    Wait wait{file, false, 0};
    for (;;) {
        if (file.closing())
            return -TU_EBADF;
        auto before = c.count();
        if (!before) {
            if (auto error = wait.park())
                return error;
            continue;
        }
        const auto amount = c.semaphore ? uint64_t(1) : before;
        if (!__atomic_compare_exchange_n(&c.value, &before, before - amount, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        // Writers can be waiting for different amounts of space. Like
        // eventfd on Linux, a fault in the subsequent copy consumes the read.
        c.writers.wake_all();
        if (before == maximum)
            c.events.notify();
        return transfer.out(transfer.context, 0, &amount, sizeof(amount)) ? long(sizeof(amount))
                                                                          : -TU_EFAULT;
    }
}

long write_counter(File& file, Transfer& transfer, size_t bytes) {
    uint64_t amount;
    if (bytes != sizeof(amount))
        return -TU_EINVAL;
    if (!transfer.in(transfer.context, 0, &amount, sizeof(amount)))
        return -TU_EFAULT;
    if (amount > maximum)
        return -TU_EINVAL;
    auto& c = counter(file);
    Wait wait{file, true, amount};
    for (;;) {
        if (file.closing())
            return -TU_EBADF;
        auto before = c.count();
        if (before > maximum - amount) {
            if (auto error = wait.park())
                return error;
            continue;
        }
        if (!__atomic_compare_exchange_n(&c.value, &before, before + amount, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        if (!before && amount)
            c.readers.wake_all();
        // Persistent edge observers may have rearmed since a previous write.
        if (amount)
            c.events.notify();
        return sizeof(amount);
    }
}

const Operations operations{
    .read = read_counter,
    .write = write_counter,
    .ioctl = nullptr,
    .release =
        [](File& f) {
            counter(f).~Counter();
            memory::deallocate(f.context);
        },
    .ready =
        [](File& f) {
            const auto n = counter(f).count();
            return (n ? unsigned(TU_POLLIN) : 0u) | (n < maximum ? unsigned(TU_POLLOUT) : 0u);
        },
    .source = [](File& f) { return &counter(f).events; },
    .stat =
        [](File& f, tunix_stat& out) {
            out.st_mode = 0600;
            out.st_nlink = 1;
            out.st_ino = counter(f).charge.identity();
        },
    .write_empty = true,
    .transferable = true,
    .close_last = [](File& f) { counter(f).close(); },
    .read_empty = true,
};
}

long eventfd(Files& files, unsigned initial, unsigned flags) {
    if (flags & ~(unsigned(TU_EFD_SEMAPHORE) | TU_O_NONBLOCK | TU_O_CLOEXEC))
        return -TU_EINVAL;
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(Counter) + sizeof(File)) != task_resource::Error::none)
        return -TU_ENOMEM;
    auto* storage = memory::allocate(sizeof(Counter), alignof(Counter));
    if (!storage)
        return -TU_ENOMEM;
    auto* description = memory::allocate(sizeof(File), alignof(File));
    if (!description) {
        memory::deallocate(storage);
        return -TU_ENOMEM;
    }
    auto* c = new (storage) Counter{};
    charge.commit();
    c->charge = static_cast<task_resource::Ticket&&>(charge);
    c->value = initial;
    c->semaphore = flags & TU_EFD_SEMAPHORE;
    auto* file = new (description) File{};
    file->flags = TU_O_RDWR | (flags & TU_O_NONBLOCK);
    file->context = c;
    file->operations = &operations;
    const auto result = install_reference(files, *file, flags & TU_O_CLOEXEC,
                                          TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_STAT |
                                              TU_RIGHT_POLL | TU_RIGHT_SETFL | TU_RIGHT_TRANSFER);
    put(file);
    return result;
}
}
