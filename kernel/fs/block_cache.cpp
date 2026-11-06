#include <kernel/storage_profile.hpp>
#include <kernel/block_cache.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/virtual_memory.hpp>
#include <new>

namespace kernel::cache {
namespace {
thread::Mutex registry_mutex;
Object* objects[block::max_devices]{};

struct Backing {
    Object object;
    const block::Device* device;
    block::WriteOwner owner{};
    thread::Mutex readers{}, writers{};
    memory::PageAllocation read_buffer{}, write_buffer{};
};

long bytes_io(Backing& backing, uint64_t offset, void* data, size_t bytes, bool write) {
    const auto& device = *backing.device;
    const auto sector = device.geometry.sector_bytes;
    if (!bytes || offset % sector || bytes % sector || bytes > io_pages * page_size ||
        offset / sector >= device.geometry.sectors ||
        bytes / sector > device.geometry.sectors - offset / sector)
        return -TU_EINVAL;
    block::Io request;
    auto error = block::submit(
        device,
        {write ? block::Operation::write : block::Operation::read, offset / sector,
         uint32_t(bytes / sector), bytes, block::Service::writeback},
        write ? data : nullptr, request, backing.owner.epoch() ? &backing.owner : nullptr);
    if (error != block::Error::none)
        return error == block::Error::busy || error == block::Error::no_memory ? -TU_EAGAIN
                                                                               : -TU_EIO;
    error = block::wait(request, write ? nullptr : data, bytes);
    const auto released = block::release(request);
    return error == block::Error::none && released ? 0 : -TU_EIO;
}

long masked_write(Backing& backing, uint64_t page, const void* data) {
    const auto owned = backing.object.owned_sectors
                           ? backing.object.owned_sectors(backing.object.mask_context, page)
                           : 0;
    const unsigned stride = backing.device->geometry.sector_bytes / 512;
    for (unsigned slice = 0; slice < 8;) {
        if (owned & (1u << slice)) {
            if ((owned & (((1u << stride) - 1) << slice)) != (((1u << stride) - 1) << slice))
                return -TU_EIO;
            slice += stride;
            continue;
        }
        const auto first = slice;
        while (slice < 8 && !(owned & (1u << slice)))
            ++slice;
        if ((slice - first) % stride)
            return -TU_EIO;
        if (auto error =
                bytes_io(backing, page * page_size + first * 512,
                         const_cast<uint8_t*>(static_cast<const uint8_t*>(data) + first * 512),
                         (slice - first) * 512, true))
            return error;
    }
    return 0;
}

long io(Backing& backing, uint64_t page, void* data, block::Operation operation) {
    if (operation == block::Operation::write)
        return masked_write(backing, page, data);
    const auto& device = *backing.device;
    const auto sectors = uint32_t(page_size / device.geometry.sector_bytes);
    if (page >= device.geometry.sectors / sectors)
        return -TU_EIO;
    block::Io request;
    auto error = block::submit(
        device, {operation, page * sectors, sectors, page_size, block::Service::writeback},
        operation == block::Operation::write ? data : nullptr, request,
        backing.owner.epoch() ? &backing.owner : nullptr);
    if (error != block::Error::none)
        return (error == block::Error::busy || error == block::Error::no_memory) ? -TU_EAGAIN
                                                                                 : -TU_EIO;
    error = block::wait(request, operation == block::Operation::read ? data : nullptr, page_size);
    const bool released = block::release(request);
    return error == block::Error::none && released ? 0 : -TU_EIO;
}

long range_io(Backing& backing, uint64_t page, void* const* output, const void* const* input,
              unsigned count) {
    const bool write = input != nullptr;
    if (write && backing.object.owned_sectors) {
        bool masked = false;
        for (unsigned i = 0; i < count; ++i)
            masked |= backing.object.owned_sectors(backing.object.mask_context, page + i) != 0;
        if (masked) {
            for (unsigned i = 0; i < count; ++i)
                if (auto error = masked_write(backing, page + i, input[i]))
                    return error;
            return 0;
        }
    }
    auto& mutex = write ? backing.writers : backing.readers;
    if (!mutex.lock())
        return -TU_EINTR;

    struct Unlock {
        thread::Mutex& m;

        ~Unlock() {
            m.unlock();
        }
    } unlock{mutex};

    const auto& device = *backing.device;
    const auto sectors = uint32_t(page_size / device.geometry.sector_bytes);
    if (!count || count > backing.object.max_io_pages ||
        page >= device.geometry.sectors / sectors ||
        count > device.geometry.sectors / sectors - page)
        return -TU_EIO;
    auto* buffer = static_cast<uint8_t*>((write ? backing.write_buffer : backing.read_buffer).base);
    if (write)
        for (unsigned p = 0; p < count; ++p)
            x86::copy_ram(buffer + p * page_size, input[p], page_size);
    block::Io request;
    // Speculative/multi-page reads use ordinary credits; demand single-page
    // fills and writes retain the prepaid progress slots when those are full.
    auto error = block::submit(
        device,
        {write ? block::Operation::write : block::Operation::read, page * sectors, count * sectors,
         count * page_size, write ? block::Service::writeback : block::Service::ordinary},
        write ? buffer : nullptr, request, backing.owner.epoch() ? &backing.owner : nullptr);
    if (error != block::Error::none)
        return error == block::Error::busy || error == block::Error::no_memory ? -TU_EAGAIN
                                                                               : -TU_EIO;
    // Submit snapshots writes. The ticket/staging remain owned until asynchronous
    // completion and retirement; uncertain DMA is retained by the driver ledger.
    error = block::wait(request, write ? nullptr : buffer, count * page_size);
    const bool released = block::release(request);
    if (error != block::Error::none || !released)
        return -TU_EIO;
    if (!write)
        for (unsigned p = 0; p < count; ++p)
            x86::copy_ram(output[p], buffer + p * page_size, page_size);
    return 0;
}

}

long device_io(Object& object, uint64_t offset, void* data, size_t bytes, bool write,
               uint64_t owner) {
    if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE) != owner ||
        (write && (!owner || !object.writable)))
        return -TU_EACCES;
    if (const auto error = __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE))
        return error;
    return bytes_io(*static_cast<Backing*>(object.context), offset, data, bytes, write);
}

long device_read_ranges(Object& object, const block::ReadSpan* spans, unsigned count,
                        unsigned depth, uint64_t owner, bool demand) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::block_read, 0);
    if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE) != owner ||
        (!owner && !__atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE)))
        return -TU_EACCES;
    if (const auto error = __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE))
        return error;
    auto& backing = *static_cast<Backing*>(object.context);
    if (!backing.readers.lock())
        return -TU_EINTR;
    const auto result = block::read_scattered(
        *backing.device, spans, count, backing.read_buffer.base, object.max_io_pages * page_size,
        depth, owner ? &backing.owner : nullptr, x86::copy_ram,
        demand ? block::Service::writeback : block::Service::ordinary);
    backing.readers.unlock();
    if (result == block::Error::uncertain)
        poison(object, -TU_EIO);
    return result == block::Error::none                                        ? 0
           : result == block::Error::busy || result == block::Error::no_memory ? -TU_EAGAIN
                                                                               : -TU_EIO;
}

long device_write_ranges(Object& object, const block::WriteSpan* spans, unsigned count,
                         unsigned depth, uint64_t owner) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::block_write, 0);
    if (!owner || object.exclusive != owner || !object.writable)
        return -TU_EACCES;
    if (const auto error = __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE))
        return error;
    auto& b = *static_cast<Backing*>(object.context);
    if (!b.writers.lock())
        return -TU_EINTR;
    const auto result =
        block::write_scattered(*b.device, spans, count, b.write_buffer.base,
                               object.max_io_pages * page_size, depth, &b.owner, x86::copy_ram);
    b.writers.unlock();
    if (result == block::Error::uncertain)
        poison(object, -TU_EIO);
    return result == block::Error::none                                        ? 0
           : result == block::Error::busy || result == block::Error::no_memory ? -TU_EAGAIN
                                                                               : -TU_EIO;
}

long device_flush(Object& object, uint64_t owner) {
    if (!owner || object.exclusive != owner)
        return -TU_EACCES;
    return object.flush(object.context);
}

Object* block_object(const block::Device& device) {
    unsigned index = 0;
    while (index < block::device_count() && block::device(index) != &device)
        ++index;
    if (index >= block::max_devices || index == block::device_count() || !registry_mutex.lock())
        return nullptr;

    struct Unlock {
        ~Unlock() {
            registry_mutex.unlock();
        }
    } unlock;

    if (objects[index]) {
        retain(*objects[index]);
        return objects[index];
    }
    const auto sectors = uint32_t(page_size / device.geometry.sector_bytes);
    if (!sectors || device.geometry.sectors % sectors || device.geometry.max_sectors < sectors)
        return nullptr;
    auto* storage = memory::allocate(sizeof(Backing), alignof(Backing));
    if (!storage)
        return nullptr;
    auto* backing = new (storage)
        Backing{{Kind::metadata, device.geometry.writable, nullptr,
                 [](void* p, uint64_t page, void* data) {
                     return io(*static_cast<Backing*>(p), page, data, block::Operation::read);
                 },
                 [](void* p, uint64_t page, const void* data) {
                     return io(*static_cast<Backing*>(p), page, const_cast<void*>(data),
                               block::Operation::write);
                 },
                 [](void* p) -> long {
                     auto& backing = *static_cast<Backing*>(p);
                     auto& device = *backing.device;
                     block::Io request;
                     const auto submitted = block::submit(
                         device, {block::Operation::flush, 0, 0, 0, block::Service::writeback},
                         nullptr, request, backing.owner.epoch() ? &backing.owner : nullptr);
                     if (submitted != block::Error::none)
                         return submitted == block::Error::busy ? -TU_EAGAIN : -TU_EIO;
                     const auto error = block::wait(request);
                     const bool released = block::release(request);
                     return error == block::Error::none && released ? 0 : -TU_EIO;
                 },
                 [](Object* object) {
                     auto* backing = reinterpret_cast<Backing*>(object);
                     memory::free_pages(backing->read_buffer);
                     memory::free_pages(backing->write_buffer);
                     backing->~Backing();
                     memory::deallocate(backing);
                 }},
                &device};
    backing->object.context = backing;
    backing->object.completion_clean = true;
    backing->object.begin_read = [](void* p) -> long {
        return block::acquire_read(*static_cast<Backing*>(p)->device) ? 0 : -TU_EAGAIN;
    };
    backing->object.end_read = [](void* p) {
        if (!block::release_read(*static_cast<Backing*>(p)->device))
            debug::panic("block-cache", "media read lease ownership lost");
    };
    backing->object.begin_write = [](void* p, uint64_t& epoch) -> long {
        auto& b = *static_cast<Backing*>(p);
        if (!block::acquire_write(*b.device, b.owner))
            return -TU_EBUSY;
        epoch = b.owner.epoch();
        return 0;
    };
    backing->object.end_write = [](void* p) {
        return block::release_write(static_cast<Backing*>(p)->owner);
    };
    const auto maximum = device.geometry.max_sectors / sectors;
    backing->object.max_io_pages = maximum < io_pages ? maximum : io_pages;
    backing->read_buffer = memory::allocate_pages(backing->object.max_io_pages);
    backing->write_buffer = memory::allocate_pages(backing->object.max_io_pages);
    if (!backing->read_buffer.base || !backing->write_buffer.base) {
        release(&backing->object);
        return nullptr;
    }
    backing->object.read_pages = [](void* p, uint64_t first, void* const* out, unsigned count) {
        return range_io(*static_cast<Backing*>(p), first, out, nullptr, count);
    };
    backing->object.write_pages = [](void* p, uint64_t first, const void* const* in,
                                     unsigned count) {
        return range_io(*static_cast<Backing*>(p), first, nullptr, in, count);
    };
    objects[index] = &backing->object; // Boot-long device identity; aliases share one cache.
    retain(backing->object);
    return &backing->object;
}
}
