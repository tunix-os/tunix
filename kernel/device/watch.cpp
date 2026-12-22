// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "tree_internal.hpp"
#include "../proc/user_internal.hpp"

namespace kernel::devtree {
namespace {
struct Reader {
    task_resource::Ticket charge;
    uint64_t cursor = 0;
    uint32_t kinds = 0;
};

struct Slab {
    task_resource::Ticket charge;
    OwnedArray<Catalog::Slot> slots;
    Slab* next = nullptr;
};

Slab* slabs;
size_t subscribers, capacity;

template <class T> T* make() {
    auto* storage = memory::allocate(sizeof(T), alignof(T));
    return storage ? new (storage) T{} : nullptr;
}

template <class T> void destroy(T* object) {
    if (object) {
        object->~T();
        memory::deallocate(object);
    }
}

bool reserve_bytes(task_resource::Ticket& ticket, size_t size) {
    using namespace task_resource;
    if (reserve(ticket, Kind::metadata, Origin::user, size) != Error::none)
        return false;
    ticket.commit();
    return true;
}

// One shared retention window, independent cursors. Budget for a complete
// disconnect/reconnect burst plus lifecycle changes. The page-sized minimum
// is a growth unit, not a limit. Allocation failure never blocks a producer.
bool prepare(Reader* new_reader) {
    auto subscribe = [&] {
        if (new_reader) {
            ++subscribers;
            new_reader->cursor = catalog.sequence();
        }
    };
    size_t target, count;
    {
        LockedIrq guard(lock);
        if (!new_reader && !subscribers)
            return true;
        constexpr size_t minimum = 4096 / sizeof(Catalog::Slot);
        static_assert(minimum);
        if (catalog.count() > (SIZE_MAX / sizeof(Catalog::Slot) - minimum) / 4)
            return false;
        target = catalog.count() * 4 + minimum;
        if (target <= capacity) {
            // Pin the existing journal before dropping the lock. Otherwise
            // a concurrent last close could detach it under the new reader.
            subscribe();
            return true;
        }
        count = capacity > target - capacity ? capacity : target - capacity;
    }
    Slab* fresh = make<Slab>();
    if (fresh) {
        if (reserve_bytes(fresh->charge, sizeof(Slab) + count * sizeof(Catalog::Slot)) &&
            fresh->slots.allocate(count)) {
            for (size_t i = 1; i < count; ++i)
                fresh->slots[i - 1].next = &fresh->slots[i];
        } else {
            destroy(fresh);
            fresh = nullptr;
        }
    }
    bool ready;
    {
        LockedIrq guard(lock);
        if (fresh && (new_reader || subscribers) && capacity < target) {
            catalog.extend(fresh->slots.data, &fresh->slots[count - 1]);
            fresh->next = slabs;
            slabs = fresh;
            capacity += count;
            fresh = nullptr;
        }
        ready = capacity != 0;
        if (ready)
            subscribe();
    }
    destroy(fresh);
    return ready;
}

void release(vfs::File& file) {
    Slab* retired = nullptr;
    {
        LockedIrq guard(lock);
        if (!--subscribers) {
            catalog.forget();
            retired = slabs;
            slabs = nullptr;
            capacity = 0;
        }
    }
    while (retired) {
        auto* next = retired->next;
        destroy(retired);
        retired = next;
    }
    destroy(static_cast<Reader*>(file.context));
}

unsigned readable(vfs::File& file) {
    if (file.closing())
        return TU_POLLHUP;
    auto& reader = *static_cast<Reader*>(file.context);
    LockedIrq guard(lock);
    const auto result = catalog.next(reader.cursor, reader.kinds, nullptr);
    return result < 0 ? TU_POLLERR : result > 0 ? TU_POLLIN : 0;
}

// A reservation serializes aliases of this description. Release it before a
// blocking wait so a snapshot from another thread can always rebase the watch.
long drain(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    auto& reader = *static_cast<Reader*>(file.context);
    size_t done = 0;
    while (bytes - done >= sizeof(tunix_device_event)) {
        tunix_device_event event{};
        {
            LockedIrq guard(lock);
            const long result = catalog.next(reader.cursor, reader.kinds, &event);
            if (result <= 0)
                return done ? long(done) : result;
        }
        if (!transfer.out(transfer.context, done, &event, sizeof(event)))
            return done ? long(done) : -TU_EFAULT;
        done += sizeof(event);
        LockedIrq guard(lock);
        reader.cursor = event.device.sequence;
    }
    return long(done);
}

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    if (bytes < sizeof(tunix_device_event))
        return -TU_EMSGSIZE;
    for (;;) {
        int64_t position;
        if (!vfs::position_begin(file, position))
            return -TU_EINTR;
        const auto result = drain(file, transfer, bytes);
        vfs::position_end(file, position);
        if (result || file.closing())
            return result;
        if (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK)
            return -TU_EAGAIN;
        // Signal delivery must wake a blocked reader even when the machine
        // has no more device changes. Register only after releasing position.
        user::InterruptWait registration(changed);
        if (changed.wait([](void* p) { return readable(*static_cast<vfs::File*>(p)) != 0; }, &file,
                         UINT64_MAX, true) != thread::WaitResult::ready)
            return -TU_EINTR;
    }
}

void stat(vfs::File&, tunix_stat& result) {
    result = {};
    result.st_mode = TU_S_IFCHR | 0400;
    result.st_nlink = 1;
}

const vfs::Operations operations{.read = read,
                                 .write = nullptr,
                                 .ioctl = nullptr,
                                 .release = release,
                                 .ready = readable,
                                 .source = [](vfs::File&) { return &events; },
                                 .stat = stat,
                                 .close_last = [](vfs::File&) { wake(); },
                                 .mandatory_cloexec = true};

long watch(user::Process& p, const tunix_device_control& r) {
    if ((r.flags & ~TU_O_NONBLOCK) || (r.kinds & ~(TU_DEV_MASK(TU_DEV_KIND_END) - 1)))
        return -TU_EINVAL;
    auto* reader = make<Reader>();
    auto* file = make<vfs::File>();
    if (!reader || !file || !reserve_bytes(reader->charge, sizeof(Reader) + sizeof(vfs::File)) ||
        !prepare(reader)) {
        destroy(file);
        destroy(reader);
        return -TU_ENOMEM;
    }
    reader->kinds = r.kinds;
    file->context = reader;
    file->operations = &operations;
    file->flags = TU_O_RDONLY | r.flags;
    const auto result = vfs::install_reference(
        *p.files, *file, true, TU_RIGHT_READ | TU_RIGHT_POLL | TU_RIGHT_STAT | TU_RIGHT_SETFL);
    vfs::put(file);
    return result;
}

long snapshot(user::Process& p, tunix_device_control& r, uintptr_t address, Reader* reader) {
    const uint64_t available = r.count;
    if (available > (UINTPTR_MAX - r.data) / sizeof(tunix_device_record))
        return -TU_EINVAL;
    const unsigned filter = reader ? reader->kinds : 0;
    r.count = 0;
    {
        LockedIrq guard(lock);
        if (changes)
            return -TU_EAGAIN;
        if (catalog.exhausted())
            return -TU_EOVERFLOW;
        r.sequence = catalog.sequence();
        r.reload = !filter || (filter & TU_DEV_MASK(TU_DEV_POLICY)) ? reload_pending : 0;
        // An unfiltered sizing request is constant time. In particular a
        // manager growing its buffer need not copy the same prefix twice.
        if (!filter && available < catalog.count())
            r.count = catalog.count();
    }
    if (r.count)
        return user::copy_to(*p.space, address, &r, sizeof(r)) ? -TU_ENOSPC : -TU_EFAULT;
    uint64_t cursor = 0;
    for (;;) {
        tunix_device_record record;
        {
            LockedIrq guard(lock);
            if (changes || catalog.sequence() != r.sequence)
                return -TU_EAGAIN;
            const auto* next = catalog.after(cursor);
            if (!next)
                break;
            cursor = next->record.id;
            if (filter && !(filter & TU_DEV_MASK(next->record.kind)))
                continue;
            record = next->record;
        }
        if (r.count < available &&
            !user::copy_to(*p.space, r.data + r.count * sizeof(record), &record, sizeof(record)))
            return -TU_EFAULT;
        ++r.count;
    }
    if (!user::copy_to(*p.space, address, &r, sizeof(r)))
        return -TU_EFAULT;
    if (r.count > available)
        return -TU_ENOSPC;
    if (reader) {
        // Changes after the final sequence check belong to the stream. Even
        // rollover during copyout is observable via the normal overflow path.
        LockedIrq guard(lock);
        reader->cursor = r.sequence;
    }
    return 0;
}

long snapshot(user::Process& p, tunix_device_control& r, uintptr_t address) {
    if (r.fd == -1)
        return snapshot(p, r, address, nullptr);
    vfs::File* file;
    if (const auto error = vfs::get(*p.files, r.fd, TU_RIGHT_READ, file))
        return error;
    int64_t position;
    long result;
    if (file->operations != &operations)
        result = -TU_EINVAL;
    else if (!vfs::position_begin(*file, position))
        result = -TU_EINTR;
    else {
        result = snapshot(p, r, address, static_cast<Reader*>(file->context));
        vfs::position_end(*file, position);
    }
    vfs::put(file);
    return result;
}
}

void grow_journal() {
    prepare(nullptr);
}

long control(uintptr_t address) {
    auto& p = *user::current_task()->process;
    tunix_device_control r;
    if (!user::copy_from(*p.space, &r, address, sizeof(r)))
        return -TU_EFAULT;
    if (r.version != TUNIX_DEVICE_MANAGER_VERSION || r.bytes != sizeof(r) ||
        (r.operation != TU_DEVM_WATCH && (r.flags || r.kinds)) ||
        (r.operation != TU_DEVM_SNAPSHOT && r.operation != TU_DEVM_FROM_FD && r.fd))
        return -TU_EINVAL;
    // A watch admitted before confinement retains its own interest mask
    // and may need to resynchronize. Ambient discovery still requires access.
    if (user::capability_mode(p) && r.operation != TU_DEVM_FROM_FD &&
        !(r.operation == TU_DEVM_SNAPSHOT && r.fd >= 0))
        return -TU_EPERM;
    if (r.operation == TU_DEVM_WATCH)
        return r.data || r.count || r.sequence || r.reload ? -TU_EINVAL : watch(p, r);
    if (r.operation == TU_DEVM_SNAPSHOT)
        return snapshot(p, r, address);
    return manage(p, r);
}
}
