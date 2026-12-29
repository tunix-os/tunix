// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/audio.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/vfs.hpp>
#include "../../../proc/user_internal.hpp"

namespace kernel::usb::audio {
namespace {
constinit SpinLock inventory;
constinit Device* devices{};
constinit uint64_t epoch = 1;
constinit ipc::PollSource changes;

template <class T> T* create() {
    auto* p = memory::allocate(sizeof(T), alignof(T));
    return p ? new (p) T{} : nullptr;
}

template <class T> void destroy(T* p) {
    p->~T();
    memory::deallocate(p);
}

struct Bus {
    uint64_t process, image, seen;
};

bool matches(uint64_t incarnation, uint64_t image) {
    auto& p = *user::current_task()->process;
    return p.incarnation == incarnation &&
           __atomic_load_n(&p.image_epoch, __ATOMIC_ACQUIRE) == image &&
           user::active_service_role(p) == service_image::Role::usb_audio_driver;
}

long install(const vfs::Operations& operations, void* context) {
    auto* file = create<vfs::File>();
    if (!file)
        return -TU_ENOMEM;
    file->operations = &operations;
    file->flags = TU_O_RDWR | TU_O_NONBLOCK;
    file->context = context;
    const auto fd = vfs::install_reference(*user::current_task()->process->files, *file, true,
                                           TU_RIGHT_IOCTL | TU_RIGHT_POLL | TU_RIGHT_STAT);
    if (fd < 0)
        file->context = nullptr;
    vfs::put(file);
    return fd;
}

void close(Stream& s) {
    __atomic_store_n(&s.closed, true, __ATOMIC_RELEASE);
    s.worker.kick();
    s.release();
}

long submit(Stream& s, const tunix_usb_audio_batch& b) {
    const auto head = __atomic_load_n(&s.submitted, __ATOMIC_RELAXED);
    if (head == UINT64_MAX)
        return -TU_EOVERFLOW;
    if (head - s.reaped >= s.request.depth)
        return -TU_EAGAIN;
    const auto slot = head % s.request.depth;
    const auto first = slot * s.request.packets;
    auto* sizes = s.lengths.data + first;
    auto& space = *user::current_task()->process->space;
    if (s.input()) {
        if (b.lengths || b.data || b.bytes)
            return -TU_EINVAL;
        for (unsigned i = 0; i < s.request.packets; ++i)
            sizes[i] = s.maximum;
    } else {
        if (!user::copy_from(space, sizes, b.lengths, s.request.packets * sizeof(*sizes)))
            return -TU_EFAULT;
        size_t used = 0;
        for (unsigned i = 0; i < s.request.packets; ++i) {
            const auto bytes = sizes[i];
            if (bytes > s.maximum || used + bytes > b.bytes || b.data > UINTPTR_MAX - used)
                return -TU_EINVAL;
            if (bytes && !user::copy_from(space, s.packet(first + i), b.data + used, bytes))
                return -TU_EFAULT;
            used += bytes;
        }
        if (used != b.bytes)
            return -TU_EINVAL;
    }
    s.batches[slot] = {b.sequence, 0, 0};
    __atomic_store_n(&s.submitted, head + 1, __ATOMIC_RELEASE);
    s.worker.kick();
    return 0;
}

long reap(Stream& s, tunix_usb_audio_batch& b, vfs::Transfer& transfer) {
    const auto tail = __atomic_load_n(&s.reaped, __ATOMIC_RELAXED);
    if (tail == __atomic_load_n(&s.completed, __ATOMIC_ACQUIRE))
        return -TU_EAGAIN;
    const auto slot = tail % s.request.depth;
    const auto first = slot * s.request.packets;
    const auto& batch = s.batches[slot];
    b.sequence = batch.cookie;
    b.completed_ns = batch.time;
    b.losses = batch.lost;
    if (s.input()) {
        auto& space = *user::current_task()->process->space;
        const auto* sizes = s.lengths.data + first;
        if (b.bytes < s.maximum * s.request.packets)
            return -TU_EMSGSIZE;
        b.bytes = 0;
        for (unsigned i = 0; i < s.request.packets; ++i) {
            if (b.data > UINTPTR_MAX - b.bytes ||
                (sizes[i] &&
                 !user::copy_to(space, b.data + b.bytes, s.packet(first + i), sizes[i])))
                return -TU_EFAULT;
            b.bytes += sizes[i];
        }
        if (!user::copy_to(space, b.lengths, sizes, sizeof(*sizes) * s.request.packets))
            return -TU_EFAULT;
    }
    if (!transfer.out(transfer.context, 0, &b, sizeof(b)))
        return -TU_EFAULT;
    __atomic_store_n(&s.reaped, tail + 1, __ATOMIC_RELEASE);
    return 0;
}

long io(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t) {
    auto& s = *static_cast<Stream*>(file.context);
    if (!matches(s.process, s.image))
        return -TU_EPERM;
    if (command != TU_USB_AUDIO_QUEUE && command != TU_USB_AUDIO_REAP)
        return -TU_ENOTTY;
    tunix_usb_audio_batch b{};
    if (!transfer.in(transfer.context, 0, &b, sizeof(b)))
        return -TU_EFAULT;
    if (!s.client.lock())
        return -TU_EINTR;
    const auto result = __atomic_load_n(&s.disconnected, __ATOMIC_ACQUIRE) ? -TU_ENODEV
                        : command == TU_USB_AUDIO_QUEUE                    ? submit(s, b)
                                                                           : reap(s, b, transfer);
    s.client.unlock();
    return result;
}

unsigned ready(vfs::File& file) {
    auto& s = *static_cast<Stream*>(file.context);
    if (__atomic_load_n(&s.disconnected, __ATOMIC_ACQUIRE))
        return TU_POLLHUP;
    return __atomic_load_n(&s.completed, __ATOMIC_ACQUIRE) !=
                   __atomic_load_n(&s.reaped, __ATOMIC_ACQUIRE)
               ? TU_POLLIN
               : 0;
}

const vfs::Operations transport{
    .read = nullptr,
    .write = nullptr,
    .ioctl = io,
    .release =
        [](vfs::File& f) {
            if (f.context)
                close(*static_cast<Stream*>(f.context));
        },
    .ready = ready,
    .source = [](vfs::File& f) { return &static_cast<Stream*>(f.context)->events; },
    .mandatory_cloexec = true};

Device* find(uint64_t id) {
    for (auto* d = devices; d; d = d->next)
        if (d->description.id == id)
            return d;
    return nullptr;
}

long query(Bus& bus, uint64_t command, vfs::Transfer& transfer) {
    tunix_usb_audio_device query{};
    if (!transfer.in(transfer.context, 0, &query, sizeof(query)))
        return -TU_EFAULT;
    if (command == TU_USB_AUDIO_NEXT) {
        {
            LockedIrq guard(inventory);
            if (!query.id)
                __atomic_store_n(&bus.seen, epoch, __ATOMIC_RELEASE);
            Device* next = nullptr;
            for (auto* d = devices; d; d = d->next)
                if (d->description.id > query.id &&
                    (!next || d->description.id < next->description.id))
                    next = d;
            if (!next)
                return -TU_ENOENT;
            query = next->description;
        }
        return transfer.out(transfer.context, 0, &query, sizeof(query)) ? 0 : -TU_EFAULT;
    }
    Device* d;
    {
        LockedIrq guard(inventory);
        d = find(query.id);
        if (!d)
            return -TU_ENODEV;
        if (query.bytes < d->configuration.size)
            return -TU_EMSGSIZE;
        __atomic_add_fetch(&d->references, 1u, __ATOMIC_RELAXED);
    }
    const auto ok = user::copy_to(*user::current_task()->process->space, query.data,
                                  d->configuration.data, d->configuration.size);
    d->release();
    return ok ? 0 : -TU_EFAULT;
}

long transact(Bus& bus, vfs::Transfer& transfer, Request& r) {
    Worker worker;
    {
        LockedIrq guard(inventory);
        auto* d = find(r.clock.id ? r.clock.id : r.open.id);
        if (!d)
            return -TU_ENODEV;
        __atomic_add_fetch(&r.references, 1u, __ATOMIC_RELAXED);
        if (d->tail)
            d->tail->next = &r;
        else
            d->head = &r;
        d->tail = &r;
        worker = d->worker;
    }
    worker.kick();
    // Authority can disappear during a slow USB transaction. Never keep
    // the driver's stack or user pointer in the controller work list.
    user::InterruptWait wait(r.done);
    const auto result = r.done.wait(
        [](void* p) {
            return __atomic_load_n(&static_cast<Request*>(p)->completed, __ATOMIC_ACQUIRE);
        },
        &r, clock::now() + 3000000000ull, true);
    if (result != thread::WaitResult::ready) {
        __atomic_store_n(&r.abandoned, true, __ATOMIC_RELEASE);
        return result == thread::WaitResult::timed_out ? -TU_ETIMEDOUT : -TU_EINTR;
    }
    if (r.error)
        return r.error;
    if (r.clock.id)
        return transfer.out(transfer.context, 0, &r.clock, sizeof(r.clock)) ? 0 : -TU_EFAULT;

    // One reference belongs to the controller until verified retirement.
    // Transfer the request's other reference to the new file on success.
    r.stream->process = bus.process;
    r.stream->image = bus.image;
    const auto fd = install(transport, r.stream);
    if (fd >= 0)
        r.stream = nullptr;
    return fd;
}

long operate(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t) {
    auto& bus = *static_cast<Bus*>(file.context);
    if (!matches(bus.process, bus.image))
        return -TU_EPERM;
    if (command == TU_USB_AUDIO_NEXT || command == TU_USB_AUDIO_DESCRIBE)
        return query(bus, command, transfer);
    if (command != TU_USB_AUDIO_OPEN && command != TU_USB_AUDIO_RATE)
        return -TU_ENOTTY;
    auto* r = create<Request>();
    if (!r)
        return -TU_ENOMEM;
    const bool valid =
        command == TU_USB_AUDIO_OPEN
            ? transfer.in(transfer.context, 0, &r->open, sizeof(r->open)) && r->open.id
            : transfer.in(transfer.context, 0, &r->clock, sizeof(r->clock)) && r->clock.id;
    const auto result = valid ? transact(bus, transfer, *r) : -TU_EINVAL;
    r->release();
    return result;
}

unsigned changed(vfs::File& file) {
    auto& bus = *static_cast<Bus*>(file.context);
    return __atomic_load_n(&bus.seen, __ATOMIC_ACQUIRE) != __atomic_load_n(&epoch, __ATOMIC_ACQUIRE)
               ? TU_POLLIN
               : 0;
}

const vfs::Operations catalog{.read = nullptr,
                              .write = nullptr,
                              .ioctl = operate,
                              .release =
                                  [](vfs::File& f) {
                                      if (f.context)
                                          destroy(static_cast<Bus*>(f.context));
                                  },
                              .ready = changed,
                              .source = [](vfs::File&) { return &changes; },
                              .mandatory_cloexec = true};
} // namespace

void Worker::kick() const {
    __atomic_add_fetch(sequence, uint64_t(1), __ATOMIC_RELEASE);
    task->wake_one();
}

void Stream::disconnect() {
    __atomic_store_n(&disconnected, true, __ATOMIC_RELEASE);
    events.notify();
}

void Stream::release() {
    if (!__atomic_sub_fetch(&references, 1u, __ATOMIC_ACQ_REL)) {
        if (memory.base && !memory::free_pages(memory))
            debug::panic("usb-audio", "driver pages not retired");
        destroy(this);
    }
}

void Request::finish(long result) {
    error = result;
    __atomic_store_n(&completed, true, __ATOMIC_RELEASE);
    done.wake_all();
    release();
}

void Request::release() {
    if (!__atomic_sub_fetch(&references, 1u, __ATOMIC_ACQ_REL)) {
        if (stream)
            close(*stream);
        destroy(this);
    }
}

long directory() {
    auto& p = *user::current_task()->process;
    if (user::capability_mode(p) ||
        user::active_service_role(p) != service_image::Role::usb_audio_driver)
        return -TU_EPERM;
    auto* bus = create<Bus>();
    if (!bus)
        return -TU_ENOMEM;
    *bus = {p.incarnation, p.image_epoch, 0};
    const auto fd = install(catalog, bus);
    if (fd < 0)
        destroy(bus);
    return fd;
}

void publish(Device& d) {
    {
        LockedIrq guard(inventory);
        d.next = devices;
        devices = &d;
        __atomic_add_fetch(&epoch, uint64_t(1), __ATOMIC_RELEASE);
    }
    changes.notify();
}

void withdraw(Device& d) {
    {
        LockedIrq guard(inventory);
        for (auto** p = &devices; *p; p = &(*p)->next)
            if (*p == &d) {
                *p = d.next;
                __atomic_add_fetch(&epoch, uint64_t(1), __ATOMIC_RELEASE);
                break;
            }
    }
    changes.notify();
    while (auto* r = d.take())
        r->finish(-TU_ENODEV);
}

Request* Device::take() {
    LockedIrq guard(inventory);
    auto* r = head;
    if (r) {
        head = r->next;
        if (!head)
            tail = nullptr;
        r->next = nullptr;
    }
    return r;
}

void Device::release() {
    if (!__atomic_sub_fetch(&references, 1u, __ATOMIC_ACQ_REL))
        destroy(this);
}
} // namespace kernel::usb::audio
