#include <kernel/block_cache.hpp>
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

long io(Backing& backing, uint64_t page, void* data, block::Operation operation) {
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
            for (size_t i = 0; i < page_size; ++i)
                buffer[p * page_size + i] = static_cast<const uint8_t*>(input[p])[i];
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
            for (size_t i = 0; i < page_size; ++i)
                static_cast<uint8_t*>(output[p])[i] = buffer[p * page_size + i];
    return 0;
}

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
