// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_growing_queue.hpp>
#include <kernel/scratch.hpp>
#include <kernel/storage_profile.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/ahci.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/ahci_protocol.hpp>
#include <kernel/block_device.hpp>
#include <kernel/device_admission.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/pci_intx.hpp>
#include <kernel/irq_shared.hpp>
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <new>

namespace kernel::ahci {
// Only the registered block backend can reach these transport entrypoints.
// Exposing them to callers would bypass the common media read-lease gate.
namespace {
struct Port;
struct Controller;
}

static void contain_controller(Controller&);
static block::Error submit(Port&, const block::Request&, const void*, block::Ticket&);
static bool cancel(Port&, block::Ticket);
static block::Error wait(Port&, block::Ticket, void*, size_t);
static bool release(Port&, block::Ticket);

namespace {
constexpr size_t dma_pages = 17, data_bytes = 65536;
constexpr uint64_t timeout_ns = 2'000'000'000ull;
// FLUSH CACHE drains earlier writes to persistent media. Use the first
// libata ata_eh_flush_timeouts interval, without retrying an uncertain command.
constexpr uint64_t flush_timeout_ns = 15'000'000'000ull;
constexpr uint32_t task_error = 1 | 0x20; // ERR, DF
constexpr uint32_t task_busy = 0x80 | 8;  // BSY, DRQ
constexpr device::RegisterRegion regions[]{{0, 4096, 5, true}};
constexpr device::DevicePolicy policy{
    0x414843490001,
    0x8086,
    0x2922,
    0x010601,
    0,
    255,
    regions,
    1,
    "kernel SATA DMA, persistent disk writes and cache flush; isolated Q35 HBA only",
    {32 * dma_pages * 4096, {4096, 4096 + 32 * dma_pages * 4096}, 32, 1, 3}};

struct Pending {
    memory::ScratchAllocation staging{};
    block::Request request{};
    uint64_t generation = 0;
};

struct Port {
    Controller* owner = nullptr;
    unsigned number = 0;
    volatile uint32_t* regs = nullptr;
    uint64_t iova = 0;
    memory::PageAllocation dma{};
    Identity identity{};
    device::Pending command_work;
    block::GrowingQueue<Pending>* queue = nullptr;
    thread::Mutex mutex;
    thread::WaitQueue changed;
    thread::Completion interrupt;
    uint64_t wake_sequence = 0, progress = 0, irqs = 0, issued = 0;
    // Private staging, not DMA-mapped. Bound permanently to reserved slot IDs.
    memory::PageAllocation reserve[block::Queue::reserve]{};
#if TUNIX_AHCI_TEST
    bool deny_staging = false;
#endif
};

struct Controller {
    Controller* next = nullptr;
    device::RegisterRegion region = regions[0];
    device::DevicePolicy profile = policy;

    explicit Controller(size_t index) : index(index), lifetime({index + 1, 1}) {}

    size_t index;
    uint32_t implemented = 0;
    uint64_t physical;
    memory::DeviceMapping mmio{}, config{};
    size_t register_bytes = 0;
    device::GroupLease group;
    device::Lifecycle lifetime;
    device::Pending publication;
    SpinLock state_lock;
    iommu::Engine* engine = nullptr;
    iommu::Domain domain;
    irq::SharedToken irq;
    OwnedArray<Port> ports;
    OwnedArray<Port*> disks;
    size_t disk_count = 0;
    bool failed = false, live = false, address64 = false;
};

// Published in discovery order before remapper activation; never unlinked.
Controller* controllers;
Controller** next_controller = &controllers;

struct Lock {
    thread::Mutex& mutex;

    explicit Lock(thread::Mutex& m) : mutex(m) {
        if (!mutex.lock())
            debug::panic("ahci", "mutex acquisition failed");
    }

    ~Lock() {
        mutex.unlock();
    }
};

volatile uint32_t* registers(const Controller& c) {
    return static_cast<volatile uint32_t*>(c.mmio.base);
}

volatile uint16_t* command(const Controller& c) {
    return reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(c.config.base) + 4);
}

bool failed(const Controller& c) {
    return __atomic_load_n(&c.failed, __ATOMIC_ACQUIRE);
}

void copy(void* out, const void* in, size_t count) {
    storage_profile::Scope profile(storage_profile::Phase::ahci_copy, count);
    // Both spans are private, nonoverlapping kernel RAM (including DMA staging),
    // never controller MMIO or unchecked user pointers. Keep GPR-only execution.
    x86::copy_ram(out, in, count);
}

bool wait_clear(const Controller& c, volatile uint32_t* reg, uint32_t mask) {
    const auto end = clock::now() + timeout_ns;
    while (*reg & mask) {
        if (clock::now() >= end || failed(c))
            return false;
        thread::sleep_until(clock::now() + 1000000);
    }
    return true;
}

bool irq_handler(void* context) {
    auto& c = *static_cast<Controller*>(context);
    auto* r = registers(c);
    const auto status = r[2];
    if (!status)
        return false;
    uint32_t ready = 0;
    for (auto& port : c.ports) {
        if (port.regs && (status & (1u << port.number))) {
            const auto events = port.regs[0x10 / 4];
            port.regs[0x10 / 4] = events;
            ready |= 1u << port.number;
        }
    }
    r[2] = status;
    (void)r[2]; // Flush W1C before an awakened remote worker issues another command.
    for (auto& port : c.ports)
        if (port.regs && (ready & (1u << port.number))) {
            __atomic_add_fetch(&port.irqs, uint64_t(1), __ATOMIC_RELAXED);
            port.interrupt.signal();
        }
    return true;
}

// Single command per port. DMA arena is boot-owned and never handed to clients.
// Only this worker/control thread writes command structures; IRQ only acks/wakes.
bool issue(Port& port, const Command& packet, size_t bytes, uint64_t budget_ns) {
    auto& c = *port.owner;
    if (packet.entries > max_segments || (packet.entries && !packet.prdt) || failed(c) ||
        port.regs[0x38 / 4] || port.regs[0x34 / 4])
        return false;
    auto* base = static_cast<uint8_t*>(port.dma.base);
    auto* header = reinterpret_cast<uint32_t*>(base);
    for (unsigned i = 0; i < 32; ++i)
        base[i] = 0;
    // Table: CFIS at 0, ACMD at 64, reserved to 128, then PRDT entries.
    auto* table = base + table_offset;
    for (size_t i = 0; i < 128; ++i)
        table[i] = 0;
    copy(table, packet.fis, sizeof(packet.fis));
    if (packet.entries)
        copy(table + 128, packet.prdt, packet.entries * sizeof(Prdt));
    header[0] = packet.flags | uint32_t(packet.entries) << 16;
    header[2] = uint32_t(port.iova + table_offset);
    header[3] = uint32_t((port.iova + table_offset) >> 32);
    port.interrupt.reset();
    port.regs[0x10 / 4] = UINT32_MAX;
    asm volatile("sfence" ::: "memory");
    {
        LockedIrq guard(c.state_lock);
        if (failed(c))
            return false;
        if (c.live && (!c.lifetime.enroll(port.command_work, device::Work::active) ||
                       !c.lifetime.publish_hardware(port.command_work)))
            return false;
        port.regs[0x38 / 4] = 1;
    }
    __atomic_add_fetch(&port.issued, uint64_t(1), __ATOMIC_RELAXED);
    const auto start = clock::now();
    const auto end = start + budget_ns;
    // Commands that complete before wait are observed via sticky completion.
    // On failure the command arena remains reachable until independent containment.
    while (port.regs[0x38 / 4] & 1) {
        if (failed(c))
            return false;
        const auto wake = port.interrupt.wait(end);
        port.interrupt.reset();
        // A timeout can race the completion IRQ or a slow dispatch. PxCI
        // decides whether the slot retired. Still check DMA and status below.
        const auto ci = port.regs[0x38 / 4];
        if (!(ci & 1))
            break;
        // A task-file error can leave PxCI set. Do not wait out the flush
        // budget for an error the device has already reported.
        const auto status = port.regs[0x20 / 4];
        const auto now = clock::now();
        if ((!(status & task_busy) && (status & task_error)) || wake != thread::WaitResult::ready ||
            now >= end) {
            KLOG(error, "ahci", "port=%u command=%x wait ended CI=%x TFD=%x elapsed-ms=%u wake=%u",
                 uint64_t(port.number), uint64_t(packet.fis[2]), uint64_t(ci), uint64_t(status),
                 (now - start) / 1000000, uint64_t(wake));
            return false;
        }
    }
    // A device can report completion even when the remapper rejected DMA.
    // Let the single unit fault consumer attribute queued records before this
    // worker publishes success. Unrelated, fully drained faults can then proceed.
    while (!failed(c) && (c.engine->fault_pending() || c.engine->fault_intake_active())) {
        if (clock::now() >= end)
            return false;
        thread::sleep_until(clock::now() + 1000000);
    }
    asm volatile("lfence" ::: "memory");
    const bool okay =
        !failed(c) && !(port.regs[0x20 / 4] & (task_error | task_busy)) && header[1] == bytes;
    if (okay && c.live) {
        LockedIrq guard(c.state_lock);
        if (!c.lifetime.finish(port.command_work))
            return false;
    }
    return okay;
}

bool review(void* context, uint64_t record, const pci::Function& f, const pci::CatalogRecord& entry,
            const device::GroupAuthority&, const device::DeviceLimits&, bool exposed,
            device::UnitIdentity& unit) {
    const auto& c = *static_cast<Controller*>(context);
    if (!exposed || record != c.index + 1 || !device::matches(c.profile, f) ||
        !c.engine->covers(pci::platform_catalog().epoch, f.address.segment, entry.requester) ||
        c.domain.attached || (*command(c) & 4) ||
        !pci::platform_resources().owns_memory(c.index + 2,
                                               {c.physical, c.physical + c.register_bytes}))
        return false;
    // GroupClaims invokes this for every member: blocked or firmware-owned peers
    // are not silently delegated to this controller. Only a singleton is admitted.
    unit = {c.engine, pci::platform_catalog().epoch};
    return true;
}

void worker(void* context) {
    thread::verify_migratable_worker("ahci");
    auto& port = *static_cast<Port*>(context);
    auto& c = *port.owner;
    for (;;) {
        block::Ticket ticket;
        block::Request request;
        uint64_t sequence;
        bool have;
        void* staging = nullptr;
        {
            Lock lock(port.mutex);
            sequence = __atomic_load_n(&port.wake_sequence, __ATOMIC_ACQUIRE);
            if (failed(c)) {
                // No command is active between worker iterations. Cancel queued
                // work before start() can classify it as hardware-published.
                for (unsigned i = 0; i < port.queue->slots(); ++i)
                    port.queue->cancel({i, (*port.queue)[i].generation});
                __atomic_add_fetch(&port.progress, uint64_t(1), __ATOMIC_RELEASE);
                port.changed.wake_all();
                return;
            }
            have = port.queue->start(ticket, request);
            if (have)
                staging = (*port.queue)[ticket.slot].staging.base;
        }
        if (!have) {
            struct Wait {
                Port* port;
                uint64_t sequence;
            } wait{&port, sequence};

            port.changed.wait(
                [](void* p) {
                    auto& w = *static_cast<Wait*>(p);
                    return failed(*w.port->owner) ||
                           __atomic_load_n(&w.port->wake_sequence, __ATOMIC_ACQUIRE) != w.sequence;
                },
                &wait);
            continue;
        }
        storage_profile::Scope profile(storage_profile::Phase::ahci_worker, request.bytes);
        auto* data = static_cast<uint8_t*>(port.dma.base) + 4096;
        if (request.operation == block::Operation::write)
            copy(data, staging, request.bytes);
        Command packet;
        Prdt descriptor;
        const Segment segment{port.iova + 4096, uint32_t(request.bytes)};
        const auto budget =
            request.operation == block::Operation::flush ? flush_timeout_ns : timeout_ns;
        bool okay = encode(port.identity, request, request.bytes ? &segment : nullptr,
                           request.bytes ? 1 : 0, c.address64, packet, &descriptor, 1) &&
                    issue(port, packet, request.bytes, budget);
        if (!okay)
            contain_controller(c);
        {
            Lock lock(port.mutex);
            if (okay && !failed(c)) {
                if (request.operation == block::Operation::read)
                    copy(staging, data, request.bytes);
                port.queue->finish(ticket, block::Error::none);
            } else {
                port.queue->quarantine(ticket);
            }
        }
        __atomic_add_fetch(&port.progress, uint64_t(1), __ATOMIC_RELEASE);
        port.changed.wake_all();
    }
}
}

bool claim(size_t index, uint64_t physical, size_t bytes) {
    if (index >= pci::platform_inventory().count || !bytes || (bytes & 4095) ||
        physical > UINT64_MAX - bytes ||
        !pci::platform_resources().owns_memory(index + 2, {physical, physical + bytes}))
        return false;
    const auto& f = pci::platform_inventory().functions[index];
    if (!device::matches(policy, f) || f.parent == SIZE_MAX || f.ambiguous_capabilities ||
        f.capabilities[pci::msix])
        return false;
    for (auto* c = controllers; c; c = c->next)
        if (c->index == index || c->physical == physical)
            return false;
    auto* storage = memory::allocate(sizeof(Controller), alignof(Controller));
    if (!storage)
        return false;
    auto& c = *new (storage) Controller(index);
    c.physical = physical;
    c.register_bytes = bytes;
    c.region.bytes = bytes;
    c.profile.regions = &c.region;
    *next_controller = &c;
    next_controller = &c.next;
    return true;
}

static bool enroll_controller(Controller& c, iommu::Engine* engines, size_t count,
                              const iommu::TakeoverPlan& plan, pci::Config config) {
    const auto& inv = pci::platform_inventory();
    const auto& f = inv.functions[c.index];
    iommu::Scope scope;
    if (!pci::verify_catalog_path(pci::platform_catalog(), inv, config,
                                  pci::platform_catalog().epoch, c.index + 1) ||
        iommu::resolve_unreserved(acpi::platform().io, inv, config, c.index, scope) !=
            iommu::ScopeError::none)
        return false;
    for (size_t u = 0; u < count; ++u) {
        const auto& s = plan.unit(u)->scope;
        if (scope.registers == s.registers && scope.segment == s.segment &&
            scope.vendor == s.vendor && plan.covers(u, scope.requester)) {
            if (c.engine)
                return false;
            c.engine = engines + u;
        }
    }
    if (!c.engine)
        return false;
    const auto& io = acpi::platform().io;
    const auto* ecam = pci::ecam_for_bus(io.ecam, io.ecam_count, f.address.segment, f.address.bus);
    uint64_t address;
    if (!ecam || !pci::ecam_address(*ecam, f.address, 0, 4, address))
        return false;
    c.config = memory::map_device({address}, 1);
    c.mmio = memory::map_device({c.physical}, c.register_bytes / memory::page_size);
    if (!c.config.base || !c.mmio.base)
        return false;
    c.implemented = registers(c)[3];
    const unsigned count_ports = __builtin_popcount(c.implemented);
    // The page-zero guard precedes the packed per-port DMA windows. A fully
    // populated HBA can span more than one second-level translation page.
    auto& limits = c.profile.limits;
    limits.dma_objects = count_ports;
    limits.dma_bytes = count_ports * dma_pages * memory::page_size;
    limits.iova.end = limits.iova.begin + limits.dma_bytes;
    const unsigned leaves = (limits.iova.end + (1u << 21) - 1) >> 21;
    return port_span(c.implemented, c.register_bytes) && c.ports.allocate(count_ports) &&
           c.disks.allocate(count_ports) && c.engine->attach(c.domain, scope, leaves) &&
           c.engine->block(c.domain);
}

bool enroll(iommu::Engine* engines, size_t count, const iommu::TakeoverPlan& plan,
            pci::Config config) {
    for (auto* c = controllers; c; c = c->next)
        if (!enroll_controller(*c, engines, count, plan, config))
            return false;
    return true;
}

static bool startup_failed(Controller& c, unsigned line) {
    KLOG(error, "ahci", "initialization refused line=%u", uint64_t(line));
    if (c.mmio.base) {
        for (auto& p : c.ports) {
            if (p.regs)
                KLOG(error, "ahci", "port=%u sig=%x ssts=%x tfd=%x ci=%x", uint64_t(p.number),
                     uint64_t(p.regs[0x24 / 4]), uint64_t(p.regs[0x28 / 4]),
                     uint64_t(p.regs[0x20 / 4]), uint64_t(p.regs[0x38 / 4]));
        }
    }
    contain(c.engine);
    return false;
}

static bool start_controller(Controller& c) {
    const auto& catalog = pci::platform_catalog();
    const auto& f = pci::platform_inventory().functions[c.index];
    auto* r = registers(c);
    const uint32_t implemented = r[3];
    const auto span = port_span(implemented, c.mmio.count * memory::page_size);
    if (!span || implemented != c.implemented || (r[1] & 1))
        return startup_failed(c, __LINE__);
    const auto& limits = c.profile.limits;
    device::GroupAuthority authority{catalog.epoch, 0x41484349, catalog.records[c.index].group,
                                     &c.profile, limits};
    if (!device::initialize_platform_group_claims() ||
        device::platform_group_claims().acquire(authority, c.index + 1, limits, {&c, review},
                                                c.lifetime,
                                                c.group) != device::AdmissionError::none)
        return startup_failed(c, __LINE__);
    // Source remains quiet throughout initialization. Existing MSI is explicitly disabled.
    if (f.capabilities[pci::msi]) {
        auto* msi = reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(c.config.base) +
                                                         f.capabilities[pci::msi] + 2);
        *msi = *msi & ~1u;
        if (*msi & 1)
            return startup_failed(c, __LINE__);
    }
    c.address64 = r[0] & (1u << 31);
    if (!c.lifetime.enroll(c.publication, device::Work::setup) ||
        !c.lifetime.publish_hardware(c.publication))
        return startup_failed(c, __LINE__);
    r[1] = (1u << 31); // AE, IE disabled.
    unsigned used = 0;
    for (unsigned p = 0; p < span; ++p) {
        if (!(implemented & (1u << p)))
            continue;
        auto& port = c.ports[used++];
        port.iova = limits.iova.begin + (used - 1) * dma_pages * memory::page_size;
        port.owner = &c;
        port.number = p;
        port.regs = r + (0x100 + p * 0x80) / 4;
        port.regs[0x14 / 4] = 0;
        port.regs[0x18 / 4] = port.regs[0x18 / 4] & ~1u;
        if (!wait_clear(c, port.regs + 0x18 / 4, 1u << 15))
            return startup_failed(c, __LINE__);
        port.regs[0x18 / 4] = port.regs[0x18 / 4] & ~(1u << 4);
        if (!wait_clear(c, port.regs + 0x18 / 4, 1u << 14))
            return startup_failed(c, __LINE__);
    }
    // The isolated HBA owns its complete reset scope; no chipset/boot disk reset.
    r[1] = (1u << 31) | 1;
    if (!wait_clear(c, r + 1, 1))
        return startup_failed(c, __LINE__);
    r[1] = 1u << 31;
    {
        iommu::Engine::Completion prepared;
        {
            Lock lock(c.engine->submission_mutex());
            if (!c.engine->prepare(c.domain, &prepared))
                return startup_failed(c, __LINE__);
        }
        if (!c.engine->wait(prepared))
            return startup_failed(c, __LINE__);
        for (auto& port : c.ports) {
            if (!port.regs || (port.regs[0x28 / 4] & 0xf) != 3)
                continue;
            port.dma = memory::allocate_pages(dma_pages);
            if (!port.dma.base)
                return startup_failed(c, __LINE__);
            for (size_t page = 0; page < dma_pages; ++page) {
                memory::Mapping mapping;
                if (!memory::query({uintptr_t(port.dma.base) + page * 4096}, mapping))
                    return startup_failed(c, __LINE__);
                iommu::Engine::Completion mapped;
                {
                    Lock lock(c.engine->submission_mutex());
                    if (!c.engine->map(c.domain, port.iova + page * 4096,
                                       mapping.physical.value & ~4095ull, true, true, &mapped))
                        return startup_failed(c, __LINE__);
                }
                if (!c.engine->wait(mapped))
                    return startup_failed(c, __LINE__);
            }
            for (auto& staging : port.reserve) {
                staging = memory::allocate_pages(block::Queue::reserve_bytes / 4096);
                if (!staging.base)
                    return startup_failed(c, __LINE__);
            }
            port.regs[0] = port.iova;
            port.regs[1] = 0;
            port.regs[2] = port.iova + 1024;
            port.regs[3] = 0;
            port.regs[0x30 / 4] = UINT32_MAX;
            port.regs[0x10 / 4] = UINT32_MAX;
            c.disks[c.disk_count++] = &port;
        }
    }
    pci::EcamTransport transport{acpi::platform().io.ecam, acpi::platform().io.ecam_count};
    const pci::Config config{&transport, pci::EcamTransport::read, 4096};
    pci::IntxRoute route;
    const bool routed = pci::resolve_intx(pci::platform_inventory(), config, c.index, route);
    if (!transport.release() || !routed ||
        !irq::subscribe(route.gsi, route.low, irq_handler, &c, c.irq) ||
        !irq::enable_shared(c.irq, true))
        return startup_failed(c, __LINE__);
    bool enabled = false;
    {
        LockedIrq guard(c.state_lock);
        if (!failed(c)) {
            *command(c) = (*command(c) | 6u) & ~0x400u;
            if ((*command(c) & 0x406) == 6) {
                r[2] = UINT32_MAX;
                r[1] = (1u << 31) | 2;
                enabled = true;
            }
        }
    }
    if (!enabled)
        return startup_failed(c, __LINE__);
    for (size_t i = 0; i < c.disk_count; ++i) {
        auto& port = *c.disks[i];
        port.regs[0x14 / 4] = 0x40000001; // Task-file errors and device-to-host FIS.
        port.regs[0x18 / 4] = (1u << 4) | 1;
        if (!wait_clear(c, port.regs + 0x20 / 4, 0x88) || port.regs[0x24 / 4] != 0x101)
            return startup_failed(c,
                                  __LINE__); // Signature is valid only after initial FIS reception.
        Command identify_packet{};
        identify_packet.flags = 5;
        identify_packet.entries = 1;
        identify_packet.fis[0] = 0x27;
        identify_packet.fis[1] = 0x80;
        identify_packet.fis[2] = 0xec;
        const Prdt identify_data{uint32_t(port.iova + 4096), uint32_t((port.iova + 4096) >> 32), 0,
                                 511};
        identify_packet.prdt = &identify_data;
        if (!issue(port, identify_packet, 512, timeout_ns) ||
            !identify(static_cast<uint8_t*>(port.dma.base) + 4096, 512, port.identity))
            return startup_failed(c, __LINE__);
        port.identity.geometry.max_sectors = data_bytes / port.identity.geometry.sector_bytes;
        void* storage = memory::allocate(sizeof(block::GrowingQueue<Pending>),
                                         alignof(block::GrowingQueue<Pending>));
        if (!storage)
            return startup_failed(c, __LINE__);
        port.queue = new (storage) block::GrowingQueue<Pending>(port.identity.geometry);
        if (!thread::create(worker, &port))
            return startup_failed(c, __LINE__);
        KLOG(info, "ahci", "disk=%u sectors=%u sector-bytes=%u flush=%u", uint64_t(i),
             port.identity.geometry.sectors, uint64_t(port.identity.geometry.sector_bytes),
             uint64_t(port.identity.geometry.flush));
    }
    {
        LockedIrq guard(c.state_lock);
        device::Stamp transaction;
        if (failed(c) || !c.lifetime.finish(c.publication) ||
            !c.lifetime.begin_activation(transaction) ||
            !c.lifetime.activate(transaction, device::activation_required))
            return false; // Caller retains everything on boot activation failure.
        c.live = true;
    }
    const block::Operations operations{
        [](void* context, const block::Request& request, const void* data, block::Ticket& ticket) {
            return submit(*static_cast<Port*>(context), request, data, ticket);
        },
        [](void* context, block::Ticket ticket) {
            return cancel(*static_cast<Port*>(context), ticket);
        },
        [](void* context, block::Ticket ticket, void* data, size_t capacity) {
            return wait(*static_cast<Port*>(context), ticket, data, capacity);
        },
        [](void* context, block::Ticket ticket) {
            return release(*static_cast<Port*>(context), ticket);
        },
        [](void* context, block::Ticket ticket, block::Lifecycle::State& state,
           block::Error& result) {
            auto& port = *static_cast<Port*>(context);
            if (!port.mutex.try_lock())
                return block::Error::busy;
            const bool valid = port.queue->inspect(ticket, state, result);
            port.mutex.unlock();
            return valid ? block::Error::none : block::Error::invalid;
        },
        [](void* context) {
            return __atomic_load_n(&static_cast<Port*>(context)->progress, __ATOMIC_ACQUIRE);
        },
        [](void* context, uint64_t sequence, uint64_t deadline) {
            struct Activity {
                Port* port;
                uint64_t sequence;
            } watch{static_cast<Port*>(context), sequence};
            return watch.port->changed.wait(
                       [](void* p) {
                           const auto& w = *static_cast<Activity*>(p);
                           return __atomic_load_n(&w.port->progress, __ATOMIC_ACQUIRE) !=
                                  w.sequence;
                       },
                       &watch, deadline) == thread::WaitResult::ready;
        }};
    for (size_t i = 0; i < c.disk_count; ++i) {
        const auto& address = pci::platform_inventory().functions[c.index].address;
        block::Metadata metadata{};
        metadata.transport = block::Transport::ahci;
        metadata.pci_valid = true;
        metadata.segment = address.segment;
        metadata.bus = address.bus;
        metadata.slot = address.device;
        metadata.function = address.function;
        metadata.unit = c.disks[i]->number;
        for (size_t n = 0; n < sizeof(metadata.model); ++n)
            metadata.model[n] = c.disks[i]->identity.model[n];
        for (size_t n = 0; n < sizeof(metadata.serial); ++n)
            metadata.serial[n] = c.disks[i]->identity.serial[n];
        if (!block::register_device(c.disks[i]->identity.geometry, c.disks[i], operations,
                                    metadata))
            return startup_failed(c, __LINE__);
    }
    KLOG(info, "ahci", "kernel controller ready disks=%u group=%u DMA=isolated IRQ=remapped",
         uint64_t(c.disk_count), uint64_t(authority.group));
    return true;
}

bool start() {
    for (auto* c = controllers; c; c = c->next)
        if (!start_controller(*c))
            return false;
    return true;
}

static void contain_controller(Controller& c) {
    {
        LockedIrq guard(c.state_lock);
        __atomic_store_n(&c.failed, true, __ATOMIC_RELEASE);
        device::Stamp transaction;
        c.lifetime.revoke(transaction); // Pending DMA stays enrolled; no reclamation proof.
    }
    if (c.mmio.base) {
        registers(c)[1] = registers(c)[1] & ~2u;
        (void)registers(c)[1];
    }
    if (c.config.base) {
        *command(c) = *command(c) & ~4u;
        if (*command(c) & 4)
            debug::panic("ahci", "bus master containment failed");
    }
    for (auto& port : c.ports) {
        port.interrupt.signal();
        port.changed.wake_all();
    }
}

void contain(iommu::Engine* engine) {
    for (auto* c = controllers; c; c = c->next)
        if (!engine || c->engine == engine)
            contain_controller(*c);
}

bool owns_engine(const iommu::Engine& engine) {
    for (auto* c = controllers; c; c = c->next)
        if (c->engine == &engine)
            return true;
    return false;
}

bool fault(iommu::Engine& engine, uint16_t requester) {
    for (auto* c = controllers; c; c = c->next)
        if (c->engine == &engine && c->domain.requester == requester) {
            contain(&engine);
            return true;
        }
    return false;
}

size_t disks() {
    size_t count = 0;
    for (auto* c = controllers; c; c = c->next)
        if (c->live)
            count += c->disk_count;
    return count;
}

// Diagnostic enumeration only. Ordinary I/O uses its registered port directly.
static Port* disk_port(size_t index) {
    for (auto* c = controllers; c; c = c->next) {
        if (!c->live)
            continue;
        if (index < c->disk_count)
            return c->disks[index];
        index -= c->disk_count;
    }
    return nullptr;
}

bool geometry(unsigned disk, block::Geometry& out) {
    auto* port = disk_port(disk);
    if (port)
        out = port->identity.geometry;
    return port != nullptr;
}

block::Error submit(Port& port, const block::Request& request, const void* source,
                    block::Ticket& output) {
    auto& c = *port.owner;
    auto error = block::validate(port.identity.geometry, request);
    if (error != block::Error::none)
        return error;
    if (request.operation == block::Operation::write && !source)
        return block::Error::invalid;
    if (request.service == block::Service::writeback) {
        Lock lock(port.mutex);
        block::Ticket ticket;
        if (failed(c))
            return block::Error::uncertain;
        if (!port.queue->submit(request, ticket))
            return block::Error::busy;
        auto staging = port.reserve[port.queue->reserve_index(ticket.slot)];
        if (request.operation == block::Operation::write)
            copy(staging.base, source, request.bytes);
        (*port.queue)[ticket.slot] = {staging, request, ticket.generation};
        output = ticket;
        __atomic_add_fetch(&port.wake_sequence, uint64_t(1), __ATOMIC_RELEASE);
        port.changed.wake_all();
        return block::Error::none;
    }
#if TUNIX_AHCI_TEST
    if (request.bytes && __atomic_load_n(&port.deny_staging, __ATOMIC_ACQUIRE))
        return block::Error::no_memory;
#endif
    auto staging = request.bytes ? memory::acquire_scratch((request.bytes + 4095) / 4096)
                                 : memory::ScratchAllocation{};
    if (request.bytes && !staging.base)
        return block::Error::no_memory;
    if (request.operation == block::Operation::write)
        copy(staging.base, source, request.bytes);
    bool funded = true;
    {
        Lock lock(port.mutex);
        block::Ticket ticket;
        if (!failed(c) && port.queue->needs_ordinary_slot())
            funded = port.queue->grow_ordinary();
        if (funded && !failed(c) && port.queue->submit(request, ticket)) {
            (*port.queue)[ticket.slot] = {staging, request, ticket.generation};
            output = ticket;
            __atomic_add_fetch(&port.wake_sequence, uint64_t(1), __ATOMIC_RELEASE);
            port.changed.wake_all();
            return block::Error::none;
        }
    }
    if (staging.base)
        memory::release_scratch(staging);
    if (!funded)
        return block::Error::no_memory;
    return failed(c) ? block::Error::uncertain : block::Error::busy;
}

bool cancel(Port& port, block::Ticket ticket) {
    Lock lock(port.mutex);
    const bool result = port.queue->cancel(ticket);
    __atomic_add_fetch(&port.progress, uint64_t(1), __ATOMIC_RELEASE);
    port.changed.wake_all();
    return result;
}

block::Error wait(Port& port, block::Ticket ticket, void* output, size_t capacity) {
    for (;;) {
        const auto epoch = __atomic_load_n(&port.progress, __ATOMIC_ACQUIRE);
        {
            Lock lock(port.mutex);
            block::Lifecycle::State state;
            block::Error error;
            if (!port.queue->inspect(ticket, state, error))
                return block::Error::invalid;
            if (state == block::Lifecycle::State::complete ||
                state == block::Lifecycle::State::quarantined) {
                const auto& p = (*port.queue)[ticket.slot];
                if (error == block::Error::none && p.request.operation == block::Operation::read) {
                    if (!output || capacity < p.request.bytes)
                        return block::Error::invalid;
                    copy(output, p.staging.base, p.request.bytes);
                }
                return error;
            }
        }

        struct Wait {
            Port* port;
            uint64_t epoch;
        } w{&port, epoch};

        port.changed.wait(
            [](void* p) {
                auto& w = *static_cast<Wait*>(p);
                return __atomic_load_n(&w.port->progress, __ATOMIC_ACQUIRE) != w.epoch;
            },
            &w);
    }
}

bool release(Port& port, block::Ticket ticket) {
    memory::ScratchAllocation staging;
    {
        Lock lock(port.mutex);
        if (!port.queue->release(ticket))
            return false;
        staging = (*port.queue)[ticket.slot].staging;
        (*port.queue)[ticket.slot] = {};
    }
    return port.queue->reserved(ticket.slot) || !staging.base || memory::release_scratch(staging);
}

bool statistics(unsigned disk, Statistics& out) {
    auto* port = disk_port(disk);
    if (!port)
        return false;
    auto& p = *port;
    auto& c = *p.owner;
    out = {__atomic_load_n(&p.irqs, __ATOMIC_RELAXED),
           __atomic_load_n(&p.issued, __ATOMIC_RELAXED),
           p.dma.count,
           p.regs[0x38 / 4],
           failed(c),
           bool(*command(c) & 4)};
    return true;
}
#if TUNIX_AHCI_TEST
void deny_staging(unsigned disk, bool deny) {
    if (auto* port = disk_port(disk))
        __atomic_store_n(&port->deny_staging, deny, __ATOMIC_RELEASE);
}

bool inject_unmapped(unsigned disk, bool data) {
    auto* port = disk_port(disk);
    if (!port)
        return false;
    auto& c = *port->owner;
    iommu::Engine::Completion completion;
    {
        Lock lock(c.engine->submission_mutex());
        if (!c.engine->unmap(c.domain, port->iova + (data ? 4096 : 0), &completion))
            return false;
    }
    return c.engine->wait(completion);
}
#endif

}
