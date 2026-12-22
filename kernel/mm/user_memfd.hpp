// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// memfd byte I/O shares the exact slot and compression identities of mmap.
// The callers hold one open-description reference for the entire transfer.
namespace {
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

long shared_io(SharedObject& object, vfs::Transfer& transfer, size_t bytes, uint64_t& offset,
               bool writing, bool append) {
    if (!object.memfd)
        return -TU_EINVAL;
    constexpr unsigned no_write = TU_SHM_SEAL_WRITE | TU_SHM_SEAL_FUTURE_WRITE;
    if (writing && (shared_seals(object) & no_write))
        return -TU_EPERM;
    OwnedArray<uint8_t> buffer;
    if (!buffer.allocate(bytes < 4096 ? bytes : 4096))
        return -TU_ENOMEM;
    long error = 0;
    size_t done = 0;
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
