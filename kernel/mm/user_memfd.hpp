// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// memfd byte I/O shares the exact slot and compression identities of mmap.
// The callers hold one open-description reference for the entire transfer.
namespace {
// Keep the resize barrier across one VFS transfer window. Private resident
// destinations cannot alias the file. Pin each source only for the no-fault
// copy, and let the staged path handle sparse, compressed or contended pages.
// Returning EAGAIN guarantees that no destination byte has been published.
long read_resident(SharedObject& object, vfs::Transfer& transfer, size_t done, uint64_t offset,
                   size_t wanted) {
    constexpr auto window = vfs::ReadBuffer::capacity;
    constexpr auto page = 4096u;
    ObjectTransaction transaction(object);
    const auto size = shared_size(object);
    if (offset >= size)
        return 0;
    const auto within = unsigned(offset % page);
    size_t bytes = wanted < size - offset ? wanted : size - offset;
    if (bytes > window - within)
        bytes = window - within;
    owned::Pin pins[window / page];
    uint8_t* pages[window / page];
    const auto count = (within + bytes + page - 1) / page;
    for (size_t i = 0; i < count; ++i) {
        const auto index = offset / page + i;
        auto& domain = object.domain(index);
        if (!domain.lock.try_lock())
            return -TU_EAGAIN;
        if (auto* slot = domain.find(index))
            pins[i] = owned::Pin(*slot->page);
        domain.lock.unlock();
        if (!pins[i])
            return -TU_EAGAIN;
        pages[i] = reinterpret_cast<uint8_t*>(table(pins[i].physical()));
    }
    const vfs::ResidentIo io{pages, within, bytes, nullptr, nullptr};
    const long error = transfer.resident(transfer.context, done, io);
    return error ? error : long(bytes);
}

long transfer_slot(SharedObject& object, size_t index, size_t within, void* buffer, size_t bytes,
                   bool writing, vfs::FileSizeLimit& limit) {
    auto& domain = object.domain(index);
    bool resized = false;
    for (;;) {
        owned::Ref page;
        if (!domain.lock.lock())
            debug::panic("memfd", "slot lookup outside thread");
        if (auto* slot = domain.find(index)) {
            owned::retain(*slot->page);
            page = owned::Ref(slot->page);
        }
        domain.lock.unlock();
        if (!page && !writing) {
            __builtin_memset(buffer, 0, bytes);
            return bytes;
        }

        // Reserve missing backing before extending EOF. A concurrent mapped
        // fault may install the same slot while we restore or grow the file.
        owned::Pin pin;
        SharedPage* prepared = nullptr;
        if (!page) {
            auto* storage = metadata(sizeof(SharedPage));
            const auto physical = storage ? fault_frame(object.controller, workload::ipc) : 0;
            if (!physical) {
                memory::deallocate(storage);
                return -TU_ENOMEM;
            }
            prepared = new (storage) SharedPage{};
            page = owned::reference(physical);
            release_frame(physical);
            pin = owned::Pin(*page);
            owned::shared(*page, true);
        } else {
            if (!vm::pager::restore(*page))
                return -TU_ENOMEM;
            pin = owned::Pin(*page);
            if (!pin) {
                owned::wait(*page);
                continue;
            }
        }

        const auto end = index * 4096 + within + bytes;
        if (writing && !resized && end > shared_size(object)) {
            if (auto error = resize_locked(object, end, &limit)) {
                memory::deallocate(prepared);
                return error;
            }
            resized = true;
        }
        if (prepared) {
            if (!domain.lock.lock())
                debug::panic("memfd", "slot publication outside thread");
            const bool lost = domain.find(index) != nullptr;
            if (!lost)
                domain.insert(*prepared, index, *page);
            domain.lock.unlock();
            if (lost) {
                memory::deallocate(prepared);
                continue;
            }
        }
        auto* data = reinterpret_cast<uint8_t*>(table(pin.physical())) + within;
        if (writing)
            copy(data, buffer, bytes);
        else
            copy(buffer, data, bytes);
        return bytes;
    }
}
}

long allocate_memfd(SharedObject& object, size_t offset, size_t length, vfs::FileSizeLimit& limit) {
    ObjectTransaction transaction(object);
    const auto end = offset + length;
    const auto previous = shared_size(object);
    const auto seals = shared_seals(object);
    if ((seals & (TU_SHM_SEAL_WRITE | TU_SHM_SEAL_FUTURE_WRITE)) ||
        ((seals & TU_SHM_SEAL_GROW) && end > previous))
        return -TU_EPERM;
    if (!limit.allow_growth(previous, end))
        return -TU_EFBIG;

    // Do not fault existing data back from compression or overwrite bytes
    // through a user alias. Reserve just the holes, on the creator's budget.
    // Keep new slots private until resize commits so a failing allocation
    // cannot leave a partially extended file.
    SharedPage* prepared = nullptr;
    long error = 0;
    for (size_t index = offset / 4096; index <= (end - 1) / 4096; ++index) {
        if (thread::interruption_pending()) {
            error = -TU_EINTR;
            break;
        }
        auto& domain = object.domain(index);
        if (!domain.lock.lock())
            debug::panic("memfd", "reserve outside thread");
        const bool present = domain.find(index) != nullptr;
        domain.lock.unlock();
        if (present)
            continue;
        auto* storage = metadata(sizeof(SharedPage));
        const auto physical = storage ? fault_frame(object.controller, workload::ipc) : 0;
        if (!physical) {
            memory::deallocate(storage);
            error = -TU_ENOMEM;
            break;
        }
        auto page = owned::reference(physical);
        release_frame(physical);
        owned::shared(*page, true);
        owned::retain(*page);
        auto* slot = new (storage) SharedPage{};
        slot->node.key = index;
        slot->page = page.get();
        slot->retired_next = prepared;
        prepared = slot;
    }

    if (!error && end > previous)
        error = resize_locked(object, end, &limit);
    if (error) {
        release_shared_pages(prepared);
        return error;
    }
    // A concurrent mmap fault can win the race even with resize serialized.
    // Keep its data and drop the redundant reservation in that case.
    while (prepared) {
        auto* slot = prepared;
        prepared = slot->retired_next;
        const auto index = size_t(slot->node.key);
        owned::Ref page(slot->page);
        auto& domain = object.domain(index);
        if (!domain.lock.lock())
            debug::panic("memfd", "publish outside thread");
        const bool present = domain.find(index) != nullptr;
        if (!present)
            domain.insert(*slot, index, *page);
        domain.lock.unlock();
        if (present)
            memory::deallocate(slot);
    }
    return 0;
}

long shared_io(SharedObject& object, vfs::Transfer& transfer, size_t bytes, uint64_t& offset,
               bool writing, bool append) {
    if (!object.memfd)
        return -TU_EINVAL;
    constexpr unsigned no_write = TU_SHM_SEAL_WRITE | TU_SHM_SEAL_FUTURE_WRITE;
    if (writing && (shared_seals(object) & no_write))
        return -TU_EPERM;
    size_t done = 0;
    if (!writing && transfer.resident && bytes >= 4096) {
        while (done < bytes) {
            const long n = read_resident(object, transfer, done, offset, bytes - done);
            if (n == -TU_EAGAIN)
                break;
            if (n <= 0)
                return done ? long(done) : n;
            done += n;
            offset += n;
        }
        if (done == bytes)
            return long(done);
    }
    OwnedArray<uint8_t> buffer;
    if (!buffer.allocate(bytes < 4096 ? bytes : 4096))
        return done ? long(done) : -TU_ENOMEM;
    long error = 0;
    while (done < bytes) {
        // Staging is per transfer, outside the stack. Faulting a user buffer
        // can itself require shared slot publication or a pager rendezvous.
        const auto planned = append ? shared_size(object) : offset;
        const auto left = 4096 - (planned & 4095);
        size_t chunk = bytes - done < left ? bytes - done : left;
        if (writing && !transfer.in(transfer.context, done, buffer.data, chunk)) {
            error = -TU_EFAULT;
            break;
        }
        {
            ObjectTransaction transaction(object);
            const auto extent = shared_size(object);
            if (writing && (shared_seals(object) & no_write)) {
                error = -TU_EPERM;
                break;
            }
            if (append)
                offset = extent;
            const auto within = offset & 4095;
            if (chunk > 4096 - within)
                chunk = 4096 - within;
            if (writing) {
                if (!transfer.file_size.limit_write(offset, chunk) || offset > INT64_MAX - chunk) {
                    error = -TU_EFBIG;
                    break;
                }
            } else {
                if (offset >= extent)
                    break;
                if (chunk > extent - offset)
                    chunk = extent - offset;
            }
            const long result = transfer_slot(object, offset / 4096, within, buffer.data, chunk,
                                              writing, transfer.file_size);
            if (result < 0) {
                error = result;
                break;
            }
        }
        if (!writing && !transfer.out(transfer.context, done, buffer.data, chunk)) {
            error = -TU_EFAULT;
            break;
        }
        done += chunk;
        offset += chunk;
    }
    return done ? long(done) : error;
}
