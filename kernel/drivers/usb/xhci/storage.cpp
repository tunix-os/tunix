#include "internal.hpp"
#include <kernel/block_observation.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/scratch.hpp>
#include <new>

namespace kernel::usb::xhci::detail {
using storage::BulkOnly;
using block::Error;

struct Disk {
    Disk(Controller& owner, block::Geometry geometry) : controller(owner), queue(geometry) {}

    Controller& controller;
    const block::Device* identity = nullptr;
    block::Queue queue;
    thread::Mutex mutex;
    thread::WaitQueue changed;
    uint64_t sequence = 0;
    bool online = true;

    struct Pending {
        block::Ticket ticket{};
        block::Request request{};
        memory::ScratchAllocation data{};
    } pending[block::Queue::capacity]{};

    memory::PageAllocation reserve[block::Queue::reserve]{};
    unsigned pending_count = 0;

    // With admission closed, only the last completed-ticket release can free
    // reserved staging. Request staging is never mapped into the controller.
    void take_unused_reserve(memory::PageAllocation (&out)[block::Queue::reserve]) {
        if (online || pending_count)
            return;
        for (unsigned i = 0; i < block::Queue::reserve; ++i) {
            out[i] = reserve[i];
            reserve[i] = {};
        }
    }

    void notify() {
        __atomic_add_fetch(&sequence, uint64_t(1), __ATOMIC_RELEASE);
        changed.wake_all();
    }
};

namespace {
constinit thread::Mutex disk_publication;

struct Guard {
    thread::Mutex& lock;

    explicit Guard(thread::Mutex& mutex) : lock(mutex) {
        if (!lock.lock())
            debug::panic("usb-storage", "invalid lock context");
    }

    ~Guard() {
        lock.unlock();
    }
};

bool online(void* p) {
    return __atomic_load_n(&static_cast<Disk*>(p)->online, __ATOMIC_ACQUIRE);
}

Error submit(void* context, const block::Request& request, const void* source,
             block::Ticket& ticket) {
    auto& disk = *static_cast<Disk*>(context);
    if (!online(&disk))
        return Error::io;

    const bool reserved = request.service == block::Service::writeback;
    memory::ScratchAllocation staging;
    if (request.bytes && !reserved) {
        staging = memory::acquire_scratch((request.bytes + 4095) / 4096);
        if (!staging.base)
            return Error::no_memory;
        if (request.operation == block::Operation::write)
            x86::copy_ram(staging.base, source, request.bytes);
    }
    bool accepted;
    {
        Guard lock(disk.mutex);
        accepted = online(&disk) && disk.queue.submit(request, ticket);
        if (accepted) {
            if (reserved && request.bytes) {
                staging = disk.reserve[ticket.slot - block::Queue::ordinary_capacity];
                if (request.operation == block::Operation::write)
                    x86::copy_ram(staging.base, source, request.bytes);
            }
            disk.pending[ticket.slot] = {ticket, request, staging};
            ++disk.pending_count;
        }
    }
    if (!accepted) {
        if (staging.base)
            memory::release_scratch(staging);
        return online(&disk) ? Error::busy : Error::io;
    }
    auto& c = disk.controller;
    __atomic_add_fetch(&c.storage_work, uint64_t(1), __ATOMIC_RELEASE);
    c.wake.wake_one();
    return Error::none;
}

uint64_t observe(void* p) {
    return __atomic_load_n(&static_cast<Disk*>(p)->sequence, __ATOMIC_ACQUIRE);
}

bool activity(void* p, uint64_t observed, uint64_t deadline) {
    struct Watch {
        Disk& disk;
        uint64_t observed;
    } watch{*static_cast<Disk*>(p), observed};
    return watch.disk.changed.wait([](void* p) {
        auto& w = *static_cast<Watch*>(p);
        return observe(&w.disk) != w.observed;
    }, &watch, deadline) == thread::WaitResult::ready;
}

Error wait(void* p, block::Ticket ticket, void* data, size_t capacity) {
    auto& disk = *static_cast<Disk*>(p);
    for (;;) {
        const auto sequence = observe(&disk);
        {
            Guard lock(disk.mutex);
            block::Lifecycle::State state;
            Error result;
            if (!disk.queue.inspect(ticket, state, result))
                return Error::invalid;
            if (state == block::Lifecycle::State::complete ||
                state == block::Lifecycle::State::quarantined) {
                const auto& pending = disk.pending[ticket.slot];
                if (result == Error::none && pending.request.operation == block::Operation::read) {
                    if (!data || capacity < pending.request.bytes)
                        return Error::invalid;
                    x86::copy_ram(data, pending.data.base, pending.request.bytes);
                }
                return result;
            }
        }
        activity(&disk, sequence, UINT64_MAX);
    }
}

const block::Operations operations{
    submit,
    [](void* p, block::Ticket ticket) {
        auto& disk = *static_cast<Disk*>(p);
        bool cancelled;
        {
            Guard lock(disk.mutex);
            cancelled = disk.queue.cancel(ticket);
        }
        if (cancelled)
            disk.notify();
        return cancelled;
    },
    wait,
    [](void* p, block::Ticket ticket) {
        auto& disk = *static_cast<Disk*>(p);
        memory::ScratchAllocation staging;
        memory::PageAllocation unused[block::Queue::reserve]{};
        {
            Guard lock(disk.mutex);
            if (!disk.queue.release(ticket))
                return false;
            staging = disk.pending[ticket.slot].data;
            disk.pending[ticket.slot] = {};
            --disk.pending_count;
            disk.take_unused_reserve(unused);
        }
        for (auto entry : unused)
            if (entry.base)
                memory::free_pages(entry);
        return ticket.slot >= block::Queue::ordinary_capacity || !staging.base ||
               memory::release_scratch(staging);
    },
    [](void* p, block::Ticket ticket, block::Lifecycle::State& state, Error& error) {
        auto& disk = *static_cast<Disk*>(p);
        if (!disk.mutex.try_lock())
            return Error::busy;
        const bool valid = disk.queue.inspect(ticket, state, error);
        disk.mutex.unlock();
        return valid ? Error::none : Error::invalid;
    },
    observe, activity, online
};

struct Session {
    Controller& controller;
    Controller::Device& device;
    bool unknown_event = false;
    bool lost = false;

    BulkOnly::Link link() {
        return {this, page(controller, device.page + 3), page(controller, controller.storage_page),
                transfer, clear_halt};
    }

    static BulkOnly::Transfer transfer(void* p, bool in, bool payload, unsigned length,
                                       unsigned& actual) {
        auto& self = *static_cast<Session*>(p);
        auto& c = self.controller;
        auto& d = self.device;
        auto& endpoint = d.bulk[in];
        const auto index = endpoint.index();
        const auto portsc = c.capability.operation + 0x400 + (d.port - 1) * 16;
        actual = 0;
        if (d.retiring || !(read(c, portsc) & 1)) {
            close_root(c, d.port);
            self.lost = true;
            return BulkOnly::Transfer::lost;
        }
        const Trb request{iova(payload ? c.storage_page : d.page + 3), length,
                          (1u << 10) | (1u << 5) | (in ? 1u << 2 : 0)};
        uint64_t ticket;
        if (!endpoint.ring.submit(&request, 1, ticket)) {
            self.unknown_event = true;
            return BulkOnly::Transfer::lost;
        }
        asm volatile("sfence" ::: "memory");
        write(c, c.capability.doorbells + d.slot * 4, index);

        const auto deadline = clock::now() + 5000000000ull;
        while (clock::now() < deadline) {
            const auto observed = __atomic_load_n(&c.interrupts, __ATOMIC_ACQUIRE);
            Trb event;
            unsigned budget = 256;
            while (budget && c.events.pop(event)) {
                --budget;
                acknowledge(c);
                const unsigned type = (event.control >> 10) & 63;
                if (type == 34)
                    continue;
                if (type != 32 || (event.control >> 24) != d.slot ||
                    ((event.control >> 16) & 31) != index) {
                    const bool known = runtime_event(c, event);
                    if (known && !d.retiring)
                        continue;
                    self.unknown_event = !known;
                    self.lost = true;
                    return BulkOnly::Transfer::lost;
                }
                if (retire_disconnected_transfer(c, d, event, endpoint.ring, index)) {
                    self.lost = true;
                    return BulkOnly::Transfer::lost;
                }
                const unsigned code = event.status >> 24, residual = event.status & 0xffffff;
                if ((event.control & 4) || event.parameter != ticket) {
                    self.unknown_event = true;
                    return BulkOnly::Transfer::lost;
                }
                if (residual <= length) {
                    actual = length - residual;
                    if (code == 6)
                        return BulkOnly::Transfer::stalled;
                    if ((code == 1 || (code == 13 && in)) && endpoint.ring.complete(ticket))
                        return BulkOnly::Transfer::complete;
                }
                KLOG(error, "usb-storage", "bulk transfer failed endpoint=%u code=%u residual=%u",
                     uint64_t(index), uint64_t(code), uint64_t(residual));
                self.lost = true;
                return BulkOnly::Transfer::lost;
            }
            if (!(read(c, portsc) & 1)) {
                close_root(c, d.port);
                break;
            }
            if (budget) {
                // Sample port state even when link loss generates no new IRQ.
                const auto check_port = clock::now() + 100000000;
                wait_interrupt(c, observed, check_port < deadline ? check_port : deadline);
            }
        }
        self.lost = true;
        return BulkOnly::Transfer::lost;
    }

    static bool clear_halt(void* p, bool in) {
        auto& self = *static_cast<Session*>(p);
        auto& c = self.controller;
        auto& d = self.device;
        auto& ep = d.bulk[in];
        const uint32_t control_bits = (uint32_t(d.slot) << 24) | (ep.index() << 16);
        Trb completion;
        size_t actual;
        // The stalled Normal TRB remains owned until Reset Endpoint and
        // Set TR Dequeue Pointer complete. Clear the device-side halt too.
        if (!command(c, {0, 0, (14u << 10) | control_bits}, completion) ||
            !control(c, d, {0x02, 1, 0, ep.address, 0}, actual) ||
            !command(c, {ep.ring.next_dequeue(), 0, (16u << 10) | control_bits}, completion)) {
            self.unknown_event = !d.retiring;
            self.lost = true;
            return false;
        }
        return ep.ring.complete(ep.ring.pointer(0));
    }
};

bool register_disk(Controller& c, Controller::Device& d, block::Geometry geometry,
                   block::Metadata metadata) {
    auto* allocation = memory::allocate(sizeof(Disk), alignof(Disk));
    if (!allocation)
        return false;
    auto* disk = new (allocation) Disk(c, geometry);
    // The progress class covers metadata reads as well as writeback, even
    // on read-only disks. Both classes must have storage before publication.
    bool reserved = true;
    for (auto& entry : disk->reserve) {
        entry = memory::allocate_pages(block::Queue::reserve_bytes / 4096);
        reserved &= entry.base != nullptr;
    }
    if (reserved) {
        Guard lock(disk_publication);
        disk->identity = block::register_device(geometry, disk, operations, metadata);
        if (disk->identity) {
            d.disk = disk;
            return true;
        }
    }
    for (auto entry : disk->reserve)
        if (entry.base)
            memory::free_pages(entry);
    disk->~Disk();
    memory::deallocate(disk);
    return false;
}
}

bool prepare_storage(Controller& c, Controller::Device& d, const Configuration& config) {
    if (d.hub)
        return true;
    const EndpointDescription* endpoints[2]{};
    for (unsigned a = 0; a < config.alternate_count; ++a) {
        const auto& interface = config.alternates[a];
        if (interface.alternate || interface.device_class != 8 || interface.subclass != 6 ||
            interface.protocol != 0x50 || interface.endpoint_count != 2)
            continue;
        for (unsigned i = 0; i < 2; ++i) {
            const auto& e = interface.endpoints[i];
            if (e.attributes == 2)
                endpoints[e.address >> 7] = &e;
        }
        break; // One transparent SCSI BOT interface and LUN zero per device.
    }
    if (!endpoints[0] || !endpoints[1])
        return true;
    for (unsigned i = 0; i < 2; ++i) {
        const auto ring_page = d.page + device_pages - 2 + i;
        auto& ep = d.bulk[i];
        ep.address = endpoints[i]->address;
        if (!bulk_context(page(c, d.page), 4096, c.capability.context64, page(c, d.page + 1),
                          d.rate, *endpoints[i], iova(ring_page)) ||
            !ep.ring.initialize(reinterpret_cast<Trb*>(page(c, ring_page)), iova(ring_page), 256))
            return false;
        Trb completion;
        if (!command(c, {iova(d.page), 0, (12u << 10) | (uint32_t(d.slot) << 24)}, completion))
            return false;
    }

    if (!set_configuration(c, d, config.value))
        return false;
    block::Geometry geometry;
    block::Metadata metadata;
    metadata.transport = block::Transport::usb;
    const auto& address = pci::platform_inventory().functions[c.index].address;
    metadata.pci_valid = true;
    metadata.segment = address.segment;
    metadata.bus = address.bus;
    metadata.slot = address.device;
    metadata.function = address.function;
    metadata.unit = c.ordinal + max_controllers * c.next_disk_unit;
    Session session{c, d};
    if (!d.bot.identify(session.link(), geometry, metadata.model)) {
        KLOG(warning, "usb-storage", "media probe refused port=%u", uint64_t(d.port));
        if (session.unknown_event)
            return false;
        if (session.lost)
            return retire(c, d);
        return true;
    }
    if (!register_disk(c, d, geometry, metadata)) {
        KLOG(warning, "usb-storage", "disk registration refused port=%u", uint64_t(d.port));
        return true;
    }
    ++c.next_disk_unit;
    KLOG(info, "usb-storage", "unit=%u sectors=%u sector-bytes=%u writable=%u speed=%u",
         uint64_t(metadata.unit), geometry.sectors, uint64_t(geometry.sector_bytes),
         uint64_t(geometry.writable), uint64_t(d.rate));
    return true;
}

void close_storage(Controller::Device& d) {
    if (!d.disk || !online(d.disk))
        return;
    auto& disk = *d.disk;
    memory::PageAllocation unused[block::Queue::reserve]{};
    {
        Guard lock(disk.mutex);
        __atomic_store_n(&disk.online, false, __ATOMIC_RELEASE);
        for (const auto& pending : disk.pending)
            if (pending.ticket.generation)
                disk.queue.cancel(pending.ticket);
        disk.take_unused_reserve(unused);
    }
    for (auto entry : unused)
        if (entry.base)
            memory::free_pages(entry);
    block::observation::disconnect(*disk.identity);
    disk.notify();
}

bool service_storage(Controller& c, bool& worked) {
    worked = false;
    for (unsigned n = 0; n < max_slots; ++n) {
        const unsigned index = (c.disk_cursor + n) % max_slots;
        auto& d = c.devices[index];
        if (!d.disk || d.retiring || !online(d.disk))
            continue;

        auto& disk = *d.disk;
        block::Ticket ticket;
        block::Request request;
        void* staging;
        {
            Guard lock(disk.mutex);
            if (!disk.queue.start(ticket, request))
                continue;
            staging = disk.pending[ticket.slot].data.base;
        }
        worked = true;
        c.disk_cursor = (index + 1) % max_slots;
        Session session{c, d};
        auto link = session.link();
        if (request.operation == block::Operation::write)
            x86::copy_ram(link.payload, staging, request.bytes);
        auto result = d.bot.execute(link, request);
        if (result == BulkOnly::Result::command_failed)
            result = d.bot.check_failure(link);
        if (result == BulkOnly::Result::complete && request.operation == block::Operation::read)
            x86::copy_ram(staging, link.payload, request.bytes);

        if (result == BulkOnly::Result::transport_failed) {
            close_storage(d);
            // Disable Slot fences both bulk rings and the controller-local
            // payload buffer before another disk can use it. A timeout never
            // authorizes retry of a command against this disk incarnation.
            const bool retired = !session.unknown_event && retire(c, d);
            {
                Guard lock(disk.mutex);
                if (!disk.queue.quarantine(ticket) || (retired && !disk.queue.retire(ticket)))
                    debug::panic("usb-storage", "lost active ticket during retirement");
            }
            disk.notify();
            return retired;
        }
        {
            Guard lock(disk.mutex);
            if (!disk.queue.finish(ticket, result == BulkOnly::Result::complete ? Error::none :
                                   Error::io))
                debug::panic("usb-storage", "lost completed ticket");
        }
        disk.notify();
        return true;
    }
    return true;
}
}
