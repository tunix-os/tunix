#include <kernel/storage_profile.hpp>
#include <kernel/tuning.hpp>
#include <kernel/block_cache.hpp>
#include <kernel/stable_index.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/scratch.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/virtual_memory.hpp>
#include <new>

namespace kernel::cache {
namespace {
thread::Mutex registry_mutex;
constinit StableIndex<Object*> objects;

struct Backing {
    Object object;
    const block::Device* device;
    block::WriteOwner owner{};
    thread::Mutex readers{}, writers{};
    memory::PageAllocation read_buffer{}, write_buffer{};
    block::ReadSpan read_spans[io_pages]{};
    block::WriteSpan write_spans[block::read_span_limit]{};
    unsigned transfer_pages = 0; ///< Scratch capacity for one device command.
};

// The cache owns whole pages, while the block device ends on a sector boundary.
// Keep the last partial page usable without issuing requests beyond the media.
size_t page_bytes(const Backing& backing, uint64_t page) {
    const auto& geometry = backing.device->geometry;
    const auto sectors = page_size / geometry.sector_bytes;
    const auto full_pages = geometry.sectors / sectors;
    return page < full_pages ? page_size :
           page == full_pages ? (geometry.sectors % sectors) * geometry.sector_bytes : 0;
}

long bytes_io(Backing& backing, uint64_t offset, void* data, size_t bytes, bool write,
              bool fua = false) {
    const auto& device = *backing.device;
    const auto sector = device.geometry.sector_bytes;
    if (!bytes || offset % sector || bytes % sector || bytes > io_pages * page_size ||
        offset / sector >= device.geometry.sectors ||
        bytes / sector > device.geometry.sectors - offset / sector)
        return -TU_EINVAL;
    const auto transfer = [&](block::Service service) -> long {
        block::Io request;
        const auto submitted = block::submit(
            device,
            {write ? block::Operation::write : block::Operation::read, offset / sector,
             uint32_t(bytes / sector), bytes, service, fua},
            write ? data : nullptr, request, backing.owner.epoch() ? &backing.owner : nullptr);
        if (submitted != block::Error::none)
            return submitted == block::Error::busy || submitted == block::Error::no_memory
                       ? -TU_EAGAIN
                       : -TU_EIO;
        // EAGAIN always means no ticket. Never retry an accepted request.
        const auto result = block::wait(request, write ? nullptr : data, bytes);
        const bool released = block::release(request);
        return result == block::Error::none && released ? 0 : -TU_EIO;
    };
    if (write)
        return transfer(block::Service::writeback);

    // Cold directory and inode lookups can overlap on many CPUs. Use the
    // ordinary queue first, just like a parallel file-data read. Only a
    // refused request borrows prepaid storage, one reader per backing at
    // a time through ticket release so writeback can still make progress.
    const auto result = transfer(block::Service::ordinary);
    if (result != -TU_EAGAIN || bytes > block::Queue::reserve_bytes)
        return result;
    if (!backing.readers.lock())
        return -TU_EINTR;
    const auto retry = transfer(block::Service::writeback);
    backing.readers.unlock();
    return retry;
}

template<class Write> long writable_runs(Backing& backing, uint64_t page, const void* data,
                                         size_t bytes, Write write) {
    const auto owned = backing.object.owned_sectors
                           ? backing.object.owned_sectors(backing.object.mask_context, page)
                           : 0;
    const unsigned stride = backing.device->geometry.sector_bytes / 512;
    const auto slices = unsigned(bytes / 512);
    for (unsigned slice = 0; slice < slices;) {
        if (owned & (1u << slice)) {
            if ((owned & (((1u << stride) - 1) << slice)) != (((1u << stride) - 1) << slice))
                return -TU_EIO;
            slice += stride;
            continue;
        }
        const auto first = slice;
        while (slice < slices && !(owned & (1u << slice)))
            ++slice;
        if ((slice - first) % stride)
            return -TU_EIO;
        if (auto error = write(page * page_size + first * 512,
                               static_cast<const uint8_t*>(data) + first * 512,
                               (slice - first) * 512))
            return error;
    }
    return 0;
}

long io(Backing& backing, uint64_t page, void* data, block::Operation operation) {
    const auto bytes = page_bytes(backing, page);
    if (!bytes)
        return -TU_EIO;
    if (operation == block::Operation::write)
        return writable_runs(backing, page, data, bytes,
                             [&](uint64_t at, const uint8_t* source, size_t count) {
                                 return bytes_io(backing, at, const_cast<uint8_t*>(source), count,
                                                 true);
                             });
    const auto error = bytes_io(backing, page * page_size, data, bytes, false);
    if (!error && bytes < page_size)
        __builtin_memset(static_cast<uint8_t*>(data) + bytes, 0, page_size - bytes);
    return error;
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
    if (!count || count > (write ? write_io_pages : io_pages) ||
        page > UINT64_MAX - (count - 1))
        return -TU_EIO;
    const auto tail_bytes = page_bytes(backing, page + count - 1);
    if (!tail_bytes)
        return -TU_EIO;
    block::Error error;
    if (write) {
        unsigned spans = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (auto failed = writable_runs(backing, page + i, input[i],
                                            i + 1 == count ? tail_bytes : page_size,
                                            [&](uint64_t at, const uint8_t* data, size_t bytes) -> long {
                                                if (spans == block::read_span_limit)
                                                    return -TU_EIO;
                                                backing.write_spans[spans++] = {at, data, bytes};
                                                return 0;
                                            }))
                return failed;
        }
        if (!spans)
            return 0;
        error = block::write_scattered(
            device, backing.write_spans, spans, backing.write_buffer.base,
            backing.transfer_pages * page_size, unsigned(tuning::get(tuning::write_inflight)),
            backing.owner.epoch() ? &backing.owner : nullptr, x86::copy_ram);
    } else {
        for (unsigned i = 0; i < count; ++i)
            backing.read_spans[i] = {(page + i) * page_size, output[i],
                                     i + 1 == count ? tail_bytes : page_size};
        error = block::read_scattered(
            device, backing.read_spans, count, backing.read_buffer.base,
            backing.transfer_pages * page_size, unsigned(tuning::get(tuning::read_inflight)),
            backing.owner.epoch() ? &backing.owner : nullptr, x86::copy_ram);
        if (error == block::Error::none && tail_bytes < page_size)
            __builtin_memset(static_cast<uint8_t*>(output[count - 1]) + tail_bytes, 0,
                             page_size - tail_bytes);
    }
    if (error == block::Error::uncertain)
        poison(backing.object, -TU_EIO);
    return error == block::Error::none                                       ? 0
           : error == block::Error::busy || error == block::Error::no_memory ? -TU_EAGAIN
                                                                             : -TU_EIO;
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

long device_durable_page(Object& object, uint64_t offset, const void* data, uint64_t owner) {
    if (!owner || __atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE) != owner || !object.writable)
        return -TU_EACCES;
    if (const auto error = __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE))
        return error;
    auto& b = *static_cast<Backing*>(object.context);
    const auto policy = b.device->geometry.persistence;
    if (policy == block::WritePersistence::flush)
        return -TU_ENOTSUP;
    const auto page = offset / page_size;
    if (!data || offset % page_size ||
        (object.owned_sectors && object.owned_sectors(object.mask_context, page)))
        return -TU_EINVAL;
    // A journal superblock may still have a clean alias from mount.
    // Retire it before bypassing the cache. Contention can safely use
    // the normal buffered write plus flush while nothing was issued.
    if (auto e = invalidate(object, page, 1, owner, false, false, false))
        return e == -TU_EBUSY ? -TU_ENOTSUP : e;
    const auto error = bytes_io(b, offset, const_cast<void*>(data), page_size, true,
                                policy == block::WritePersistence::fua);
    return error == -TU_EAGAIN ? -TU_ENOTSUP : error;
}

DeviceRead::~DeviceRead() {
    if (object_)
        debug::panic("cache", "live read flight destroyed");
}

long DeviceRead::start(Object& object, const block::ReadSpan* spans, unsigned count, unsigned depth,
                       uint64_t owner) {
    if (object_ || __atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE) != owner ||
        (!owner && !__atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE)))
        return -TU_EACCES;
    if (const auto error = __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE))
        return error;
    auto& b = *static_cast<Backing*>(object.context);
    if (!b.readers.lock())
        return -TU_EINTR;
    retain(object);
    object_ = &object;
    window_ = new (storage_)
        Window(*b.device, spans, count, b.read_buffer.base, b.transfer_pages * page_size, depth,
               owner ? &b.owner : nullptr, x86::copy_ram, block::Service::ordinary, false);
    window_->submit_only();
    const auto result = window_->result();
    b.readers.unlock();
    // Even an admission failure may retain accepted tickets. The caller always
    // finishes an active owner before freeing spans or retrying demand I/O.
    return result == block::Error::none ? 0 : -TU_EAGAIN;
}

long DeviceRead::finish(bool discard) {
    return advance(true, discard);
}

long DeviceRead::advance(bool wait, bool discard) {
    if (!object_)
        return 0;
    auto& b = *static_cast<Backing*>(object_->context);
    if (!b.readers.lock())
        debug::panic("cache", "cannot drain read flight");
    if (discard)
        window_->discard();
    window_->advance(wait);
    // An error still requires definitive drain of every accepted ticket.
    if (window_->result() != block::Error::none)
        (void)window_->finish();
    if (!window_->done()) {
        b.readers.unlock();
        return 0;
    }
    const auto result = window_->result();
    window_->~Window();
    window_ = nullptr;
    b.readers.unlock();
    auto* object = object_;
    object_ = nullptr;
    if (result == block::Error::uncertain)
        poison(*object, -TU_EIO);
    release(object);
    return result == block::Error::none                                        ? 0
           : result == block::Error::busy || result == block::Error::no_memory ? -TU_EAGAIN
                                                                               : -TU_EIO;
}

long device_read_ranges(Object& object, const block::ReadSpan* spans, unsigned count,
                        unsigned depth, uint64_t owner, ReadAdmission admission,
                        block::ReadDestination destination) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::block_read, 0);
    if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE) != owner ||
        (!owner && !__atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE)))
        return -TU_EACCES;
    if (const auto error = __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE))
        return error;
    auto& backing = *static_cast<Backing*>(object.context);
    const auto limit = backing.transfer_pages * page_size;
    if (!spans || !count || count > block::read_span_limit)
        return -TU_EINVAL;
    // Only a private fill can prove that merged completions target one
    // allocation. Unrelated cache pages always retain a scatter buffer.
    block::ReadSpan direct{};
    if (admission == ReadAdmission::parallel)
        direct = destination.linear(spans, count, backing.device->geometry.sector_bytes, limit);

    // A private request plan can overlap another reader. Borrow per-operation
    // gather storage on contention; the prepaid buffer guarantees progress
    // when the scratch allocator cannot supply another borrower.
    memory::ScratchAllocation private_buffer;
    if (direct.data) {
        spans = &direct;
        count = 1;
    } else if (admission == ReadAdmission::progress) {
        // Share the single prepaid read path with physical cache misses.
        if (!backing.readers.lock())
            return -TU_EINTR;
    } else if (!backing.readers.try_lock()) {
        size_t bytes = 0;
        for (unsigned i = 0; i < count && bytes < limit; ++i)
            bytes += spans[i].bytes < limit - bytes ? spans[i].bytes : limit - bytes;
        private_buffer = memory::acquire_scratch((bytes + page_size - 1) / page_size);
        if (!private_buffer.base && !backing.readers.lock())
            return -TU_EINTR;
    }
    const auto& buffer = private_buffer.base ? static_cast<memory::PageAllocation&>(private_buffer)
                                             : backing.read_buffer;
    const auto service = admission == ReadAdmission::progress ? block::Service::writeback
                                                              : block::Service::ordinary;
    block::detail::RangeWindow<false, block::ReadSpan> window(
        *backing.device, spans, count, direct.data ? direct.data : buffer.base,
        direct.data ? direct.bytes : buffer.count * page_size, depth,
        owner ? &backing.owner : nullptr, x86::copy_ram, service,
        admission != ReadAdmission::parallel && !private_buffer.base);
    const auto result = window.finish();
    if (private_buffer.base)
        memory::release_scratch(private_buffer);
    else if (!direct.data)
        backing.readers.unlock();
    if (result == block::Error::uncertain)
        poison(object, -TU_EIO);
    return result == block::Error::none                                        ? 0
           : result == block::Error::busy || result == block::Error::no_memory ? -TU_EAGAIN
                                                                               : -TU_EIO;
}

DeviceWrite::~DeviceWrite() {
    if (object_)
        debug::panic("cache", "live write flight destroyed");
}

long DeviceWrite::start(Object& object, const block::WriteSpan* spans, unsigned count,
                        unsigned depth, uint64_t owner, block::WriteSnapshot& snapshot) {
    if (object_ || !owner || object.exclusive != owner || !object.writable)
        return -TU_EACCES;
    if (const auto error = __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE))
        return error;
    auto& b = *static_cast<Backing*>(object.context);
    if (!b.writers.lock())
        return -TU_EINTR;
    retain(object);
    object_ = &object;
    window_ = new (storage_)
        Window(*b.device, spans, count, b.write_buffer.base, b.transfer_pages * page_size, depth,
               &b.owner, x86::copy_ram, block::Service::ordinary, false, &snapshot);
    window_->submit_only();
    const auto result = window_->result();
    b.writers.unlock();
    return result == block::Error::none                                        ? 0
           : result == block::Error::busy || result == block::Error::no_memory ? -TU_EAGAIN
                                                                               : -TU_EIO;
}

long DeviceWrite::advance(bool wait) {
    if (!object_)
        return 0;
    auto& b = *static_cast<Backing*>(object_->context);
    if (!b.writers.lock())
        debug::panic("cache", "cannot drain write flight");
    if (wait)
        window_->enable_progress();
    window_->advance(wait);
    if (window_->result() != block::Error::none)
        (void)window_->finish();
    if (!window_->done()) {
        b.writers.unlock();
        return 0;
    }
    const auto result = window_->result();
    window_->~Window();
    window_ = nullptr;
    b.writers.unlock();
    auto* object = object_;
    object_ = nullptr;
    if (result == block::Error::uncertain)
        poison(*object, -TU_EIO);
    release(object);
    return result == block::Error::none                                        ? 0
           : result == block::Error::busy || result == block::Error::no_memory ? -TU_EAGAIN
                                                                               : -TU_EIO;
}

long device_write_ranges(Object& object, const block::WriteSpan* spans, unsigned count,
                         unsigned depth, uint64_t owner, bool final_data) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::block_write, 0);
    if (!owner || object.exclusive != owner || !object.writable)
        return -TU_EACCES;
    if (const auto error = __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE))
        return error;
    auto& b = *static_cast<Backing*>(object.context);
    if (!b.writers.lock())
        return -TU_EINTR;
    // For a single final range on an already stable medium, FUA makes
    // that write durable without dirtying the device cache. A concurrent
    // queue may still submit a volatile write, so recheck at the fence.
    const auto& device = *b.device;
    if (final_data && count == 1 && spans && spans->data && spans->bytes &&
        spans->bytes <= block::Queue::reserve_bytes &&
        spans->bytes <= uint64_t(device.geometry.max_sectors) * device.geometry.sector_bytes &&
        device.geometry.persistence == block::WritePersistence::fua &&
        device.operations.persistent && device.operations.persistent(device.context)) {
        const auto result =
            bytes_io(b, spans->offset, const_cast<void*>(spans->data), spans->bytes, true, true);
        if (result != -TU_EAGAIN) { // EAGAIN guaranteed no submission.
            b.writers.unlock();
            if (result)
                poison(object, result);
            return result;
        }
    }
    const auto result =
        block::write_scattered(*b.device, spans, count, b.write_buffer.base,
                               b.transfer_pages * page_size, depth, &b.owner, x86::copy_ram);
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
    if (block::device(device.index) != &device)
        return nullptr;
    auto* slot = objects.prepare(device.index);
    if (!slot || !registry_mutex.lock())
        return nullptr;

    struct Unlock {
        ~Unlock() {
            registry_mutex.unlock();
        }
    } unlock;

    if (*slot) {
        retain(**slot);
        return *slot;
    }
    const auto sectors = uint32_t(page_size / device.geometry.sector_bytes);
    if (!sectors || device.geometry.max_sectors < sectors)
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
                     // A clean file-cache index alone proves nothing about
                     // a controller's volatile cache. Ask the namespace that
                     // ordered all commands, including other partitions.
                     if (backing.owner.epoch() && device.operations.persistent &&
                         device.operations.persistent(device.context))
                         return 0;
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
    backing->object.max_io_pages = io_pages;
    backing->object.max_write_pages = write_io_pages;
    backing->transfer_pages = maximum < block::range_scratch_limit / page_size
                                  ? maximum
                                  : block::range_scratch_limit / page_size;
    backing->read_buffer = memory::allocate_pages(backing->transfer_pages);
    backing->write_buffer = memory::allocate_pages(backing->transfer_pages);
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
    *slot = &backing->object; // Boot-long device identity; aliases share one cache.
    retain(backing->object);
    return &backing->object;
}
}
