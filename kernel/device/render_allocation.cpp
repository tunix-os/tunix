// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/render_allocation.hpp>
#include <kernel/poll.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/render_image.h>
#include <new>

namespace kernel::device::render_allocation {

struct Allocation {
    tunix_render_image info{};

    // Plane records live in the same allocation as this immutable header.
    // Budget-only reservations have no trailing records.
    tunix_render_plane* planes() {
        return reinterpret_cast<tunix_render_plane*>(this + 1);
    }

    user::DeviceCharge charge{};
    unsigned references = 1;
    unsigned leaves = 0;
    ipc::PollSource changed;
    Allocation* next{};
    Allocation** link{};
};

namespace {
uint64_t issued;
SpinLock allocations_lock;

uint64_t next_identity() {
    uint64_t previous = __atomic_load_n(&issued, __ATOMIC_RELAXED);
    do {
        if (previous == UINT64_MAX)
            return 0;
    } while (!__atomic_compare_exchange_n(&issued, &previous, previous + 1, true, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
    return previous + 1;
}

void unlink(Allocation& object) {
    *object.link = object.next;
    if (object.next)
        object.next->link = object.link;
    object.link = nullptr;
    object.next = nullptr;
    user::service_release_charge(object.charge);
}

struct Leaf {
    Allocation* object;
    unsigned rights;
};

void put(Allocation* object) {
    if (__atomic_sub_fetch(&object->references, 1u, __ATOMIC_ACQ_REL))
        return;
    {
        LockedIrq guard(allocations_lock);
        if (object->link)
            unlink(*object);
    }
    object->~Allocation();
    memory::deallocate(object);
}

void release(vfs::File& file) {
    auto* leaf = static_cast<Leaf*>(file.context);
    if (!__atomic_sub_fetch(&leaf->object->leaves, 1u, __ATOMIC_ACQ_REL))
        leaf->object->changed.notify();
    put(leaf->object);
    memory::deallocate(leaf);
}

// Legacy consumers cannot distinguish padding, modifiers or other formats.
// Only the original provider-private, packed BGRA8 representation projects.
long describe(const Leaf& leaf, tunix_render_allocation& result) {
    const auto& image = leaf.object->info;
    const auto& first = *leaf.object->planes();
    if (image.flags == TU_RENDER_PRESENTATION_SLOT || image.format != TU_RENDER_ARGB8888 ||
        image.modifier != TU_RENDER_MOD_PRIVATE || first.offset ||
        first.stride != uint64_t(image.width) * 4)
        return -TU_ENOTSUP;
    result = {image.provider, image.grant, image.allocation,
              {image.width, image.height, leaf.rights, 0}};
    return 0;
}

long describe_image(const Leaf& leaf, vfs::Transfer& transfer, size_t offset = 0) {
    struct {
        uint32_t version, size;
    } query;
    if (!transfer.in(transfer.context, offset, &query, sizeof(query)))
        return -TU_EFAULT;
    auto info = leaf.object->info;
    if (query.version != TU_RENDER_IMAGE_VERSION || query.size < sizeof(info))
        return -TU_EINVAL;
    info.rights = leaf.rights;
    if (!transfer.out(transfer.context, offset, &info, sizeof(info)))
        return -TU_EFAULT;
    if (query.size < info.size)
        return -TU_ENOSPC;
    return transfer.out(transfer.context, offset + sizeof(info), leaf.object->planes(),
                        info.size - sizeof(info)) ? 0 : -TU_EFAULT;
}

long publish(user::Process&, Allocation&, unsigned, uint64_t = TU_RIGHT_ALL);

unsigned watch_ready(vfs::File& file) {
    auto& allocation = *static_cast<Allocation*>(file.context);
    return __atomic_load_n(&allocation.leaves, __ATOMIC_ACQUIRE) ? 0 : TU_POLLHUP;
}

ipc::PollSource* watch_source(vfs::File& file) {
    return &static_cast<Allocation*>(file.context)->changed;
}

void watch_release(vfs::File& file) {
    put(static_cast<Allocation*>(file.context));
}

const vfs::Operations watch_ops{nullptr, nullptr, nullptr, watch_release, watch_ready, watch_source,
                                nullptr, false,   false,   nullptr,       true};

long watch(user::Process& driver, Allocation& object) {
    if (driver.incarnation != object.info.provider ||
        user::active_service_role(driver) != service_image::Role::gpu_driver)
        return -TU_EPERM;
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage)
        return -TU_ENOMEM;
    auto* file = new (storage) vfs::File;
    __atomic_add_fetch(&object.references, 1u, __ATOMIC_RELAXED);
    file->context = &object;
    file->operations = &watch_ops;
    const auto fd = vfs::install_reference(*driver.files, *file, true);
    vfs::put(file);
    return fd;
}

long ioctl(vfs::File& file, uint64_t command, vfs::Transfer& transfer, uint64_t) {
    const auto& leaf = *static_cast<Leaf*>(file.context);
    if (command == TU_RENDER_WATCH)
        return watch(*user::current_task()->process, *leaf.object);
    if (command == TU_RENDER_DESCRIBE_IMAGE)
        return describe_image(leaf, transfer);
    if (command == TU_RENDER_DESCRIBE) {
        tunix_render_allocation info;
        if (auto error = describe(leaf, info))
            return error;
        return transfer.out(transfer.context, 0, &info, sizeof(info)) ? 0 : -TU_EFAULT;
    }
    return -TU_ENOTTY;
}

const vfs::Operations operations{nullptr, nullptr, ioctl, release, nullptr, nullptr,
                                 nullptr, false,   true,  nullptr, true};

long publish(user::Process& owner, Allocation& allocation, unsigned rights,
             uint64_t descriptor_rights) {
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage)
        return -TU_ENOMEM;
    auto* leaf = static_cast<Leaf*>(memory::allocate(sizeof(Leaf), alignof(Leaf)));
    if (!leaf) {
        memory::deallocate(storage);
        return -TU_ENOMEM;
    }
    *leaf = {&allocation, rights};
    __atomic_add_fetch(&allocation.leaves, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&allocation.references, 1u, __ATOMIC_RELAXED);
    auto* file = new (storage) vfs::File;
    file->context = leaf;
    file->operations = &operations;
    const long result = vfs::install_reference(*owner.files, *file, true, descriptor_rights);
    vfs::put(file);
    return result;
}
}

long derive(vfs::File& file, vfs::Transfer& transfer, uint64_t descriptor_rights) {
    if (file.operations != &operations)
        return -TU_ENOTTY;
    const auto& leaf = *static_cast<Leaf*>(file.context);
    unsigned rights;
    if (!transfer.in(transfer.context, 0, &rights, sizeof(rights)))
        return -TU_EFAULT;
    if (!rights || (rights & ~leaf.rights))
        return -TU_EPERM;
    return publish(*user::current_task()->process, *leaf.object, rights, descriptor_rights);
}

// Called only after successful hardware retirement. Leaves retained in SCM_RIGHTS
// queues may outlive the driver, so detach the charge from its process lease here.
void retire(Allocation*& first) {
    for (;;) {
        LockedIrq guard(allocations_lock);
        if (!first)
            return;
        unlink(*first);
    }
}

static long allocate(Allocation*& first, user::Process& driver, uint64_t bytes,
                     Allocation*& object, size_t tail = 0) {
    auto* storage = memory::allocate(sizeof(Allocation) + tail, alignof(Allocation));
    if (!storage)
        return -TU_ENOMEM;
    object = new (storage) Allocation{};
    if (!user::service_display_charge(driver, bytes, object->charge)) {
        object->~Allocation();
        memory::deallocate(storage);
        return -TU_ENOMEM;
    }
    {
        LockedIrq guard(allocations_lock);
        object->next = first;
        object->link = &first;
        if (first)
            first->link = &object->next;
        first = object;
    }
    return 0;
}

static long resize_reservation(vfs::File& file, uint64_t command, vfs::Transfer& transfer,
                               uint64_t) {
    if (command != TU_RENDER_RESIZE_RESERVATION)
        return -TU_ENOTTY;
    uint64_t bytes;
    if (!transfer.in(transfer.context, 0, &bytes, sizeof(bytes)))
        return -TU_EFAULT;
    if (!bytes)
        return -TU_EINVAL;
    auto& reservation = *static_cast<Allocation*>(file.context);
    auto& process = *user::current_task()->process;
    if (process.incarnation != reservation.info.provider)
        return -TU_EPERM;
    // Retirement unlinks and releases under this same lock. A retained
    // descriptor cannot reserve bytes on behalf of a retired grant.
    LockedIrq guard(allocations_lock);
    if (!reservation.link)
        return -TU_ESTALE;
    return user::service_display_resize(process, reservation.charge, bytes) ? 0 : -TU_ENOMEM;
}

long reserve(Allocation*& first, user::Process& driver, vfs::Transfer& transfer) {
    uint64_t bytes;
    if (!transfer.in(transfer.context, 0, &bytes, sizeof(bytes)))
        return -TU_EFAULT;
    if (!bytes)
        return -TU_EINVAL;
    Allocation* object{};
    if (auto error = allocate(first, driver, bytes, object))
        return error;
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    if (!storage) {
        put(object);
        return -TU_ENOMEM;
    }
    static const vfs::Operations reservation_ops{nullptr, nullptr, resize_reservation,
                                                 watch_release};
    object->info.provider = driver.incarnation;
    auto* file = new (storage) vfs::File;
    file->context = object;
    file->operations = &reservation_ops;
    const auto fd = vfs::install_reference(*driver.files, *file, true);
    vfs::put(file);
    return fd;
}

long create(Allocation*& first, user::Process& driver, uint64_t grant, vfs::Transfer& transfer,
            bool versioned) {
    tunix_render_image image{};
    if (versioned) {
        if (!transfer.in(transfer.context, 0, &image, sizeof(image)))
            return -TU_EFAULT;
        if (image.provider || image.grant || image.allocation)
            return -TU_EINVAL;
    } else {
        tunix_render_layout layout;
        if (!transfer.in(transfer.context, 0, &layout, sizeof(layout)))
            return -TU_EFAULT;
        const auto pixels = uint64_t(layout.width) * layout.height;
        if (layout.reserved || pixels > UINT64_MAX / 4)
            return -TU_EINVAL;
        image = {TU_RENDER_IMAGE_VERSION, sizeof(tunix_render_single), 0, 0, 0,
                 layout.width, layout.height, TU_RENDER_ARGB8888, 1, TU_RENDER_MOD_PRIVATE,
                 pixels * 4, layout.rights, 0, {}};
    }
    if (!tunix_render_image_header(&image))
        return -TU_EINVAL;
    const size_t tail = image.size - sizeof(image);
    const auto metadata = sizeof(Allocation) + tail;
    if (image.bytes > UINT64_MAX - metadata)
        return -TU_EOVERFLOW;
    // Slots own a control page, never pixel storage. Their backing is always
    // an independently charged image which can outlive the registration.
    const auto charge =
        image.flags == TU_RENDER_PRESENTATION_SLOT ? memory::page_size : image.bytes;
    Allocation* object{};
    if (auto error = allocate(first, driver, charge + metadata, object, tail))
        return error;
    if (!versioned) {
        *object->planes() = {0, uint64_t(image.width) * 4, image.bytes};
    } else if (!transfer.in(transfer.context, sizeof(image), object->planes(), tail)) {
        put(object);
        return -TU_EFAULT;
    }
    if (!tunix_render_image_valid(&image, object->planes())) {
        put(object);
        return -TU_EINVAL;
    }
    image.allocation = next_identity();
    if (!image.allocation) {
        put(object);
        return -TU_EOVERFLOW;
    }
    image.provider = driver.incarnation;
    image.grant = grant;
    object->info = image;
    const auto fd = publish(driver, *object, image.rights);
    put(object);
    return fd;
}

// Only the operating driver can mint leaves. Its grant lock serializes this
// transition against retirement and other issuers. A live file description
// pins a leaf through derived descriptors, imports and in-transit rights.
static long renew(user::Process& driver, uint64_t grant, vfs::File& file,
                  tunix_render_reissue request, vfs::Transfer& transfer) {
    if (file.operations != &watch_ops)
        return -TU_EINVAL;
    auto& object = *static_cast<Allocation*>(file.context);
    auto& image = object.info;
    if (image.provider != driver.incarnation || image.grant != grant ||
        image.allocation != request.allocation)
        return -TU_ESTALE;
    if (image.flags != TU_RENDER_QUEUED_SNAPSHOT || request.sequence <= image.ready.sequence ||
        request.sequence == UINT64_MAX)
        return -TU_EINVAL;
    // Last release notifies before dropping its reference. Require that
    // notification to finish and reject outstanding watches or duplicated
    // slots. The provider owns serialization of the watch and its poll set.
    if (__atomic_load_n(&object.leaves, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&object.references, __ATOMIC_ACQUIRE) != 1 ||
        __atomic_load_n(&file.slots, __ATOMIC_ACQUIRE) != 1)
        return -TU_EBUSY;

    const auto previous = image.allocation;
    const auto sequence = image.ready.sequence;
    request.allocation = next_identity();
    if (!request.allocation)
        return -TU_EOVERFLOW;
    if (!transfer.out(transfer.context, 0, &request, sizeof(request)))
        return -TU_EFAULT;
    image.allocation = request.allocation;
    image.ready.sequence = request.sequence;
    const auto fd = publish(driver, object, TU_RENDER_SAMPLE);
    if (fd < 0) {
        image.allocation = previous;
        image.ready.sequence = sequence;
    }
    return fd;
}

long reissue(user::Process& driver, uint64_t grant, vfs::Transfer& transfer) {
    tunix_render_reissue request;
    if (!transfer.in(transfer.context, 0, &request, sizeof(request)))
        return -TU_EFAULT;
    if (request.reserved)
        return -TU_EINVAL;
    vfs::File* file{};
    if (auto error = vfs::get(*driver.files, request.watch, TU_RIGHT_POLL, file))
        return error;
    const auto result = renew(driver, grant, *file, request, transfer);
    vfs::put(file);
    return result;
}

long import(user::Process& driver, uint64_t grant, vfs::Transfer& transfer, bool versioned) {
    tunix_render_image_source source;
    if (!transfer.in(transfer.context, 0, &source, sizeof(source)))
        return -TU_EFAULT;
    if (source.reserved)
        return -TU_EINVAL;
    vfs::File* file{};
    if (auto error = vfs::get(*driver.files, source.fd, TU_RIGHT_IOCTL, file))
        return error;
    long result = -TU_EINVAL;
    if (file->operations == &operations) {
        const auto& leaf = *static_cast<Leaf*>(file->context);
        const auto& image = leaf.object->info;
        if (image.provider != driver.incarnation || image.grant != grant) {
            result = -TU_ESTALE;
        } else if (versioned) {
            result = describe_image(leaf, transfer, sizeof(source));
        } else {
            tunix_render_import request{source.fd, 0, {}};
            result = describe(leaf, request.allocation);
            if (!result && !transfer.out(transfer.context, 0, &request, sizeof(request)))
                result = -TU_EFAULT;
        }
    }
    vfs::put(file);
    return result;
}
}
