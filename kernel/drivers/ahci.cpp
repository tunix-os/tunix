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
struct Handle {
    unsigned disk = 0;
    block::Ticket ticket{};
};

static block::Error submit(unsigned, const block::Request&, const void*, Handle&);
static bool cancel(Handle);
static block::Error wait(Handle, void*, size_t);
static bool release(Handle);

namespace {
constexpr size_t port_limit = 6, dma_pages = 17, data_bytes = 65536;
constexpr uint64_t timeout_ns = 2000000000ull;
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
    {port_limit * dma_pages * 4096, {4096, (1ull << 21)}, port_limit, 1, 3}};

struct Pending {
    memory::ScratchAllocation staging{};
    block::Request request{};
    uint64_t generation = 0;
};

struct Port {
    unsigned number = 0, disk_id = 0;
    volatile uint32_t* regs = nullptr;
    uint64_t iova = 0;
    memory::PageAllocation dma{};
    Identity identity{};
    device::Pending command_work;
    block::Queue* queue = nullptr;
    thread::Mutex mutex;
    thread::WaitQueue changed;
    thread::Completion interrupt;
    uint64_t wake_sequence = 0, progress = 0, irqs = 0, issued = 0;
    Pending pending[block::Queue::capacity]{};
    // Private staging, not DMA-mapped. Bound permanently to reserved slot IDs.
    memory::PageAllocation reserve[block::Queue::reserve]{};
#if TUNIX_AHCI_TEST
    bool deny_staging = false;
#endif
};

struct Controller {
    size_t index;
    uint64_t physical;
    memory::DeviceMapping mmio{}, config{};
    device::ResourceToken resource;
    device::GroupLease group;
    device::Lifecycle lifetime{{0x41484349, 1}};
    device::Pending publication;
    SpinLock state_lock;
    iommu::Engine* engine = nullptr;
    iommu::Domain domain;
    irq::SharedToken irq;
    Port ports[port_limit];
    Port* disks[port_limit]{};
    size_t disk_count = 0;
    bool failed = false, live = false, address64 = false;
};

Controller* controller;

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

volatile uint32_t* registers() {
    return static_cast<volatile uint32_t*>(controller->mmio.base);
}

volatile uint16_t* command() {
    return reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(controller->config.base) + 4);
}

bool failed() {
    return __atomic_load_n(&controller->failed, __ATOMIC_ACQUIRE);
}

void copy(void* out, const void* in, size_t count) {
    storage_profile::Scope profile(storage_profile::Phase::ahci_copy, count);
    // Both spans are private, nonoverlapping kernel RAM (including DMA staging),
    // never controller MMIO or unchecked user pointers. Keep GPR-only execution.
    x86::copy_ram(out, in, count);
}

bool wait_clear(volatile uint32_t* reg, uint32_t mask) {
    const auto end = clock::now() + timeout_ns;
    while (*reg & mask) {
        if (clock::now() >= end || failed())
            return false;
        thread::sleep_until(clock::now() + 1000000);
    }
    return true;
}

bool irq_handler(void*) {
    auto* r = registers();
    const auto status = r[2];
    if (!status)
        return false;
    uint32_t ready = 0;
    for (auto& port : controller->ports) {
        if (port.regs && (status & (1u << port.number))) {
            const auto events = port.regs[0x10 / 4];
            port.regs[0x10 / 4] = events;
            ready |= 1u << port.number;
        }
    }
    r[2] = status;
    (void)r[2]; // Flush W1C before an awakened remote worker issues another command.
    for (auto& port : controller->ports)
        if (port.regs && (ready & (1u << port.number))) {
            __atomic_add_fetch(&port.irqs, uint64_t(1), __ATOMIC_RELAXED);
            port.interrupt.signal();
        }
    return true;
}

// Single command per port. DMA arena is boot-owned and never handed to clients.
// Only this worker/control thread writes command structures; IRQ only acks/wakes.
bool issue(Port& port, const Command& packet, size_t bytes) {
    if (failed() || port.regs[0x38 / 4] || port.regs[0x34 / 4])
        return false;
    auto* base = static_cast<uint8_t*>(port.dma.base);
    auto* header = reinterpret_cast<uint32_t*>(base);
    for (unsigned i = 0; i < 32; ++i)
        base[i] = 0;
    // Table: CFIS at 0, ACMD at 64, reserved to 128, then PRDT entries.
    auto* table = base + 2048;
    for (size_t i = 0; i < 128 + max_segments * sizeof(Prdt); ++i)
        table[i] = 0;
    copy(table, packet.fis, sizeof(packet.fis));
    copy(table + 128, packet.prdt, packet.entries * sizeof(Prdt));
    header[0] = packet.flags | uint32_t(packet.entries) << 16;
    header[2] = uint32_t(port.iova + 2048);
    header[3] = uint32_t((port.iova + 2048) >> 32);
    port.interrupt.reset();
    port.regs[0x10 / 4] = UINT32_MAX;
    asm volatile("sfence" ::: "memory");
    {
        LockedIrq guard(controller->state_lock);
        if (failed())
            return false;
        if (controller->live &&
            (!controller->lifetime.enroll(port.command_work, device::Work::active) ||
             !controller->lifetime.publish_hardware(port.command_work)))
            return false;
        port.regs[0x38 / 4] = 1;
    }
    __atomic_add_fetch(&port.issued, uint64_t(1), __ATOMIC_RELAXED);
    const auto end = clock::now() + timeout_ns;
    // Commands that complete before wait are observed via sticky completion.
    // On failure the command arena remains reachable until independent containment.
    while (port.regs[0x38 / 4] & 1) {
        if (failed())
            return false;
        const auto wake = port.interrupt.wait(end);
        port.interrupt.reset();
        if (wake != thread::WaitResult::ready || clock::now() >= end) {
            KLOG(error, "ahci", "port=%u command=%x wait ended CI=%x TFD=%x",
                 uint64_t(port.number), uint64_t(packet.fis[2]), uint64_t(port.regs[0x38 / 4]),
                 uint64_t(port.regs[0x20 / 4]));
            return false;
        }
    }
    // A device can report completion even when the remapper rejected DMA.
    // Let the single unit fault consumer attribute queued records before this
    // worker publishes success. Unrelated, fully drained faults can then proceed.
    while (!failed() &&
           (controller->engine->fault_pending() || controller->engine->fault_intake_active())) {
        if (clock::now() >= end)
            return false;
        thread::sleep_until(clock::now() + 1000000);
    }
    asm volatile("lfence" ::: "memory");
    const bool okay =
        !failed() && !(port.regs[0x20 / 4] & (1 | 0x20 | 0x80 | 8)) && header[1] == bytes;
    if (okay && controller->live) {
        LockedIrq guard(controller->state_lock);
        if (!controller->lifetime.finish(port.command_work))
            return false;
    }
    return okay;
}

bool review(void*, uint64_t record, const pci::Function& f, const pci::CatalogRecord& entry,
            const device::GroupAuthority&, const device::DeviceLimits&, bool exposed,
            device::UnitIdentity& unit) {
    const auto& c = *controller;
    device::Resource resource;
    if (!exposed || record != c.index + 1 || !device::matches(policy, f) ||
        !c.engine->covers(pci::platform_catalog().epoch, f.address.segment, entry.requester) ||
        c.domain.attached || (*command() & 4) ||
        !pci::platform_resources().inspect(c.resource, resource) || resource.owner != c.index + 2 ||
        resource.range.begin != c.physical || resource.range.end != c.physical + 4096)
        return false;
    // GroupClaims invokes this for every member: blocked or firmware-owned peers
    // are not silently delegated to this controller. Only a singleton is admitted.
    unit = {c.engine, pci::platform_catalog().epoch};
    return true;
}

void worker(void* context) {
    thread::verify_migratable_worker("ahci");
    auto& port = *static_cast<Port*>(context);
    for (;;) {
        block::Ticket ticket;
        block::Request request;
        uint64_t sequence;
        bool have;
        {
            Lock lock(port.mutex);
            sequence = __atomic_load_n(&port.wake_sequence, __ATOMIC_ACQUIRE);
            if (failed()) {
                // No command is active between worker iterations. Cancel queued
                // work before start() can classify it as hardware-published.
                for (unsigned i = 0; i < block::Queue::capacity; ++i)
                    port.queue->cancel({i, port.pending[i].generation});
                __atomic_add_fetch(&port.progress, uint64_t(1), __ATOMIC_RELEASE);
                port.changed.wake_all();
                return;
            }
            have = port.queue->start(ticket, request);
        }
        if (!have) {
            struct Wait {
                Port* port;
                uint64_t sequence;
            } wait{&port, sequence};

            port.changed.wait(
                [](void* p) {
                    auto& w = *static_cast<Wait*>(p);
                    return failed() ||
                           __atomic_load_n(&w.port->wake_sequence, __ATOMIC_ACQUIRE) != w.sequence;
                },
                &wait);
            continue;
        }
        storage_profile::Scope profile(storage_profile::Phase::ahci_worker, request.bytes);
        auto& pending = port.pending[ticket.slot];
        auto* data = static_cast<uint8_t*>(port.dma.base) + 4096;
        if (request.operation == block::Operation::write)
            copy(data, pending.staging.base, request.bytes);
        Command packet;
        const Segment segment{port.iova + 4096, uint32_t(request.bytes)};
        bool okay = encode(port.identity, request, request.bytes ? &segment : nullptr,
                           request.bytes ? 1 : 0, controller->address64, packet) &&
                    issue(port, packet, request.bytes);
        if (!okay)
            contain(controller->engine);
        {
            Lock lock(port.mutex);
            if (okay && !failed()) {
                if (request.operation == block::Operation::read)
                    copy(pending.staging.base, data, request.bytes);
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

bool claim(size_t index, uint64_t physical) {
    if (controller || index >= pci::platform_inventory().count)
        return false;
    const auto& f = pci::platform_inventory().functions[index];
    if (!device::matches(policy, f) || f.parent == UINT16_MAX || f.address.segment ||
        f.ambiguous_capabilities || f.capabilities[pci::msix])
        return false;
    auto* storage = memory::allocate(sizeof(Controller), alignof(Controller));
    if (!storage)
        return false;
    controller = new (storage) Controller{};
    controller->index = index;
    controller->physical = physical;
    return pci::reserve_platform_resource(index, device::SpaceKind::memory,
                                          {physical, physical + 4096}, index + 2,
                                          controller->resource);
}

bool enroll(iommu::Engine* engines, size_t count, const iommu::TakeoverPlan& plan,
            pci::Config config) {
    if (!controller)
        return true;
    auto& c = *controller;
    const auto& inv = pci::platform_inventory();
    const auto& f = inv.functions[c.index];
    iommu::Scope scope;
    if (!pci::verify_catalog_path(pci::platform_catalog(), inv, config,
                                  pci::platform_catalog().epoch, c.index + 1) ||
        iommu::resolve(acpi::platform().io, inv, config, c.index, scope) != iommu::ScopeError::none)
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
    if (!c.engine || !c.engine->attach(c.domain, scope) || !c.engine->block(c.domain))
        return false;
    const auto& io = acpi::platform().io;
    const auto* ecam = pci::ecam_for_bus(io.ecam, io.ecam_count, f.address.segment, f.address.bus);
    uint64_t address;
    if (!ecam || !pci::ecam_address(*ecam, f.address, 0, 4, address))
        return false;
    c.config = memory::map_device({address}, 1);
    c.mmio = memory::map_device({c.physical}, 1);
    return c.config.base && c.mmio.base;
}

static bool startup_failed(unsigned line) {
    KLOG(error, "ahci", "initialization refused line=%u", uint64_t(line));
    if (controller && controller->mmio.base) {
        for (auto& p : controller->ports) {
            if (p.regs)
                KLOG(error, "ahci", "port=%u sig=%x ssts=%x tfd=%x ci=%x", uint64_t(p.number),
                     uint64_t(p.regs[0x24 / 4]), uint64_t(p.regs[0x28 / 4]),
                     uint64_t(p.regs[0x20 / 4]), uint64_t(p.regs[0x38 / 4]));
        }
    }
    contain();
    return false;
}

bool start() {
    if (!controller)
        return true;
    auto& c = *controller;
    const auto& catalog = pci::platform_catalog();
    const auto& f = pci::platform_inventory().functions[c.index];
    device::GroupAuthority authority{catalog.epoch, 0x41484349, catalog.records[c.index].group,
                                     &policy, policy.limits};
    if (!device::initialize_platform_group_claims() ||
        device::platform_group_claims().acquire(authority, c.index + 1, policy.limits,
                                                {nullptr, review}, c.lifetime,
                                                c.group) != device::AdmissionError::none)
        return startup_failed(__LINE__);
    // Source remains quiet throughout initialization. Existing MSI is explicitly disabled.
    if (f.capabilities[pci::msi]) {
        auto* msi = reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(c.config.base) +
                                                         f.capabilities[pci::msi] + 2);
        *msi = *msi & ~1u;
        if (*msi & 1)
            return startup_failed(__LINE__);
    }
    auto* r = registers();
    if ((r[3] & ~63u) || !r[3] || (r[1] & 1))
        return startup_failed(__LINE__);
    c.address64 = r[0] & (1u << 31);
    if (!c.lifetime.enroll(c.publication, device::Work::setup) ||
        !c.lifetime.publish_hardware(c.publication))
        return startup_failed(__LINE__);
    r[1] = (1u << 31); // AE, IE disabled.
    for (unsigned p = 0; p < port_limit; ++p) {
        if (!(r[3] & (1u << p)))
            continue;
        auto& port = c.ports[p];
        port.number = p;
        port.regs = r + (0x100 + p * 0x80) / 4;
        port.regs[0x14 / 4] = 0;
        port.regs[0x18 / 4] = port.regs[0x18 / 4] & ~1u;
        if (!wait_clear(port.regs + 0x18 / 4, 1u << 15))
            return startup_failed(__LINE__);
        port.regs[0x18 / 4] = port.regs[0x18 / 4] & ~(1u << 4);
        if (!wait_clear(port.regs + 0x18 / 4, 1u << 14))
            return startup_failed(__LINE__);
    }
    // The isolated HBA owns its complete reset scope; no chipset/boot disk reset.
    r[1] = (1u << 31) | 1;
    if (!wait_clear(r + 1, 1))
        return startup_failed(__LINE__);
    r[1] = 1u << 31;
    {
        iommu::Engine::Completion prepared;
        {
            Lock lock(c.engine->submission_mutex());
            if (!c.engine->prepare(c.domain, &prepared))
                return startup_failed(__LINE__);
        }
        if (!c.engine->wait(prepared))
            return startup_failed(__LINE__);
        for (auto& port : c.ports) {
            if (!port.regs || (port.regs[0x28 / 4] & 0xf) != 3)
                continue;
            port.dma = memory::allocate_pages(dma_pages);
            if (!port.dma.base)
                return startup_failed(__LINE__);
            port.iova = 4096 + port.number * dma_pages * 4096;
            for (size_t page = 0; page < dma_pages; ++page) {
                memory::Mapping mapping;
                if (!memory::query({uintptr_t(port.dma.base) + page * 4096}, mapping))
                    return startup_failed(__LINE__);
                iommu::Engine::Completion mapped;
                {
                    Lock lock(c.engine->submission_mutex());
                    if (!c.engine->map(c.domain, port.iova + page * 4096,
                                       mapping.physical.value & ~4095ull, true, true, &mapped))
                        return startup_failed(__LINE__);
                }
                if (!c.engine->wait(mapped))
                    return startup_failed(__LINE__);
            }
            for (auto& staging : port.reserve) {
                staging = memory::allocate_pages(block::Queue::reserve_bytes / 4096);
                if (!staging.base)
                    return startup_failed(__LINE__);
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
        !irq::subscribe(route.gsi, route.low, irq_handler, nullptr, c.irq) ||
        !irq::enable_shared(c.irq, true))
        return startup_failed(__LINE__);
    {
        x86::IrqGuard guard;
        if (failed())
            return startup_failed(__LINE__);
        *command() = (*command() | 6u) & ~0x400u;
        if ((*command() & 0x406) != 6)
            return startup_failed(__LINE__);
        r[2] = UINT32_MAX;
        r[1] = (1u << 31) | 2;
    }
    for (size_t i = 0; i < c.disk_count; ++i) {
        auto& port = *c.disks[i];
        port.regs[0x14 / 4] = 0x40000001; // Task-file errors and device-to-host FIS.
        port.regs[0x18 / 4] = (1u << 4) | 1;
        if (!wait_clear(port.regs + 0x20 / 4, 0x88) || port.regs[0x24 / 4] != 0x101)
            return startup_failed(__LINE__); // Signature is valid only after initial FIS reception.
        Command identify_packet{};
        identify_packet.flags = 5;
        identify_packet.entries = 1;
        identify_packet.fis[0] = 0x27;
        identify_packet.fis[1] = 0x80;
        identify_packet.fis[2] = 0xec;
        identify_packet.prdt[0] = {uint32_t(port.iova + 4096), 0, 0, 511};
        if (!issue(port, identify_packet, 512) ||
            !identify(static_cast<uint8_t*>(port.dma.base) + 4096, 512, port.identity))
            return startup_failed(__LINE__);
        port.identity.geometry.max_sectors = data_bytes / port.identity.geometry.sector_bytes;
        void* storage = memory::allocate(sizeof(block::Queue), alignof(block::Queue));
        if (!storage)
            return startup_failed(__LINE__);
        port.queue = new (storage) block::Queue(port.identity.geometry);
        if (!thread::create(worker, &port))
            return startup_failed(__LINE__);
        KLOG(info, "ahci", "disk=%u sectors=%u sector-bytes=%u flush=%u", uint64_t(i),
             port.identity.geometry.sectors, uint64_t(port.identity.geometry.sector_bytes),
             uint64_t(port.identity.geometry.flush));
    }
    {
        LockedIrq guard(c.state_lock);
        device::Stamp transaction;
        if (failed() || !c.lifetime.finish(c.publication) ||
            !c.lifetime.begin_activation(transaction) ||
            !c.lifetime.activate(transaction, device::activation_required))
            return false; // Caller retains everything on boot activation failure.
        c.live = true;
    }
    const block::Operations operations{
        [](void* context, const block::Request& request, const void* data, block::Ticket& ticket) {
            Handle handle;
            const auto result = submit(static_cast<Port*>(context)->disk_id, request, data, handle);
            if (result == block::Error::none)
                ticket = handle.ticket;
            return result;
        },
        [](void* context, block::Ticket ticket) {
            return cancel({static_cast<Port*>(context)->disk_id, ticket});
        },
        [](void* context, block::Ticket ticket, void* data, size_t capacity) {
            return wait({static_cast<Port*>(context)->disk_id, ticket}, data, capacity);
        },
        [](void* context, block::Ticket ticket) {
            return release({static_cast<Port*>(context)->disk_id, ticket});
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
        c.disks[i]->disk_id = i;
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
            return startup_failed(__LINE__);
    }
    KLOG(info, "ahci", "kernel controller ready disks=%u group=%u DMA=isolated IRQ=remapped",
         uint64_t(c.disk_count), uint64_t(authority.group));
    return true;
}

void contain(iommu::Engine* engine) {
    if (!controller || (engine && controller->engine != engine))
        return;
    auto& c = *controller;
    {
        LockedIrq guard(c.state_lock);
        __atomic_store_n(&c.failed, true, __ATOMIC_RELEASE);
        device::Stamp transaction;
        c.lifetime.revoke(transaction); // Pending DMA stays enrolled; no reclamation proof.
    }
    if (c.mmio.base) {
        registers()[1] = registers()[1] & ~2u;
        (void)registers()[1];
    }
    if (c.config.base) {
        *command() = *command() & ~4u;
        if (*command() & 4)
            debug::panic("ahci", "bus master containment failed");
    }
    for (auto& port : c.ports) {
        port.interrupt.signal();
        port.changed.wake_all();
    }
}

bool owns_engine(const iommu::Engine& engine) {
    return controller && controller->engine == &engine;
}

bool fault(iommu::Engine& engine, uint16_t requester) {
    if (!controller || controller->engine != &engine || controller->domain.requester != requester)
        return false;
    contain(&engine);
    return true;
}

size_t disks() {
    return controller && controller->live ? controller->disk_count : 0;
}

bool geometry(unsigned disk, block::Geometry& out) {
    if (disk >= disks())
        return false;
    out = controller->disks[disk]->identity.geometry;
    return true;
}

block::Error submit(unsigned disk, const block::Request& request, const void* source,
                    Handle& output) {
    if (disk >= disks())
        return block::Error::invalid;
    auto& port = *controller->disks[disk];
    auto error = block::validate(port.identity.geometry, request);
    if (error != block::Error::none)
        return error;
    if (request.operation == block::Operation::write && !source)
        return block::Error::invalid;
    if (request.service == block::Service::writeback) {
        Lock lock(port.mutex);
        block::Ticket ticket;
        if (failed())
            return block::Error::uncertain;
        if (!port.queue->submit(request, ticket))
            return block::Error::busy;
        auto staging = port.reserve[ticket.slot - block::Queue::ordinary_capacity];
        if (request.operation == block::Operation::write)
            copy(staging.base, source, request.bytes);
        port.pending[ticket.slot] = {staging, request, ticket.generation};
        output = {disk, ticket};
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
    {
        Lock lock(port.mutex);
        block::Ticket ticket;
        if (!failed() && port.queue->submit(request, ticket)) {
            port.pending[ticket.slot] = {staging, request, ticket.generation};
            output = {disk, ticket};
            __atomic_add_fetch(&port.wake_sequence, uint64_t(1), __ATOMIC_RELEASE);
            port.changed.wake_all();
            return block::Error::none;
        }
    }
    if (staging.base)
        memory::release_scratch(staging);
    return failed() ? block::Error::uncertain : block::Error::busy;
}

bool cancel(Handle handle) {
    if (handle.disk >= disks())
        return false;
    auto& port = *controller->disks[handle.disk];
    Lock lock(port.mutex);
    const bool result = port.queue->cancel(handle.ticket);
    __atomic_add_fetch(&port.progress, uint64_t(1), __ATOMIC_RELEASE);
    port.changed.wake_all();
    return result;
}

block::Error wait(Handle handle, void* output, size_t capacity) {
    if (handle.disk >= disks())
        return block::Error::invalid;
    auto& port = *controller->disks[handle.disk];
    for (;;) {
        const auto epoch = __atomic_load_n(&port.progress, __ATOMIC_ACQUIRE);
        {
            Lock lock(port.mutex);
            block::Lifecycle::State state;
            block::Error error;
            if (!port.queue->inspect(handle.ticket, state, error))
                return block::Error::invalid;
            if (state == block::Lifecycle::State::complete ||
                state == block::Lifecycle::State::quarantined) {
                const auto& p = port.pending[handle.ticket.slot];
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

bool release(Handle handle) {
    if (handle.disk >= disks())
        return false;
    auto& port = *controller->disks[handle.disk];
    memory::ScratchAllocation staging;
    {
        Lock lock(port.mutex);
        if (!port.queue->release(handle.ticket))
            return false;
        staging = port.pending[handle.ticket.slot].staging;
        port.pending[handle.ticket.slot] = {};
    }
    return handle.ticket.slot >= block::Queue::ordinary_capacity || !staging.base ||
           memory::release_scratch(staging);
}

bool statistics(unsigned disk, Statistics& out) {
    if (disk >= disks())
        return false;
    auto& p = *controller->disks[disk];
    out = {__atomic_load_n(&p.irqs, __ATOMIC_RELAXED),
           __atomic_load_n(&p.issued, __ATOMIC_RELAXED),
           p.dma.count,
           p.regs[0x38 / 4],
           failed(),
           bool(*command() & 4)};
    return true;
}
#if TUNIX_AHCI_TEST
void deny_staging(unsigned disk, bool deny) {
    if (disk < disks())
        __atomic_store_n(&controller->disks[disk]->deny_staging, deny, __ATOMIC_RELEASE);
}

bool inject_unmapped(unsigned disk, bool data) {
    if (disk >= disks())
        return false;
    auto& c = *controller;
    iommu::Engine::Completion completion;
    {
        Lock lock(c.engine->submission_mutex());
        if (!c.engine->unmap(c.domain, c.disks[disk]->iova + (data ? 4096 : 0), &completion))
            return false;
    }
    return c.engine->wait(completion);
}
#endif

}
