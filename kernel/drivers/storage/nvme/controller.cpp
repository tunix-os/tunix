#include "internal.hpp"
#include <kernel/pci_resource_plan.hpp>
#include <kernel/platform/azw_n100.hpp>
#include <new>

namespace kernel::nvme::detail {
Controller* controllers[max_controllers]{};
unsigned controller_count;

namespace {
constexpr device::RegisterRegion regions[]{{0, 16384, 0, true}};
constexpr device::DevicePolicy policy{
    0x4e564d450001,
    0x1b36,
    0x0010,
    0x010802,
    0,
    255,
    regions,
    1,
    "kernel NVMe queues, disk writes and flush; isolated Q35 controller",
    {(uint64_t(dma_leaf_pages) << 21) - 4096,
     {4096, uint64_t(dma_leaf_pages) << 21},
     max_io_queues + 2,
     max_io_queues + 1,
     3}};

bool review(void* p, uint64_t record, const pci::Function& f, const pci::CatalogRecord&,
            const device::GroupAuthority&, const device::DeviceLimits&, bool exposed,
            device::UnitIdentity& unit) {
    auto& c = *static_cast<Controller*>(p);
    device::Resource resource;
    if (!exposed || record != c.index + 1 || !device::matches(policy, f) ||
        !c.engine->covers(pci::platform_catalog().epoch, f.address.segment, c.source.requester) ||
        c.domain.attached ||
        (*reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(c.config.base) + 4) & 4) ||
        !pci::platform_resources().inspect(c.resource, resource) || resource.owner != c.index + 2 ||
        resource.range.begin != c.physical || resource.range.end != c.physical + c.bar_bytes)
        return false;
    unit = {c.engine, pci::platform_catalog().epoch};
    return true;
}
}

uint32_t read(Controller& c, uint32_t offset) {
    return *reinterpret_cast<volatile uint32_t*>(uintptr_t(c.mmio.base) + offset);
}

void write(Controller& c, uint32_t offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t*>(uintptr_t(c.mmio.base) + offset) = value;
}

bool failed(const Controller& c) {
    return __atomic_load_n(&c.failed, __ATOMIC_ACQUIRE);
}

bool dma(Controller& c, unsigned pages, memory::PageAllocation& allocation, uint64_t& iova) {
    if (!pages || pages > dma_leaf_pages * 512 ||
        c.next_iova > c.domain.arena_bytes() - uint64_t(pages) * 4096)
        return false;
    allocation = memory::allocate_pages(pages);
    if (!allocation.base)
        return false;
    iova = c.next_iova;
    c.next_iova += uint64_t(pages) * 4096;
    // Backing is retained on every partial mapping failure. No implicit rollback
    // can free pages that a controller may already have observed.
    for (unsigned page = 0; page < pages; ++page) {
        memory::Mapping mapping;
        if (!memory::query({uintptr_t(allocation.base) + page * 4096}, mapping))
            return false;
        iommu::Engine::Completion token;
        bool submitted;
        {
            Lock lock(c.engine->submission_mutex());
            submitted = c.engine->map(c.domain, iova + page * 4096,
                                      mapping.physical.value & ~4095ull, true, true, &token);
        }
        if (!submitted || !c.engine->wait(token))
            return false;
    }
    return true;
}

bool acquire(Controller& c) {
    // The physical board retains the complete group across both VT-d units.
    // Its private transfer proof replaces a singleton claim, not group ownership.
    if (c.physical_readonly)
        return platform::azw_n100::retained_nvme(c.index, c.physical, c.bar_bytes);
    const auto& catalog = pci::platform_catalog();
    device::GroupAuthority authority{catalog.epoch, 0x4e564d45, catalog.records[c.index].group,
                                     &policy, policy.limits};
    return device::initialize_platform_group_claims() &&
           device::platform_group_claims().acquire(authority, c.index + 1, policy.limits,
                                                   {&c, review}, c.lifetime,
                                                   c.group) == device::AdmissionError::none;
}
}

namespace kernel::nvme {
using namespace detail;

bool claim(size_t index, uint64_t bar, size_t bytes) {
    if (controller_count == max_controllers || index >= pci::platform_inventory().count || !bar ||
        (bar & 4095) || bytes != 16384 || bar > UINT64_MAX - bytes)
        return false;
    const auto& f = pci::platform_inventory().functions[index];
    if (!device::matches(policy, f) || f.parent == UINT16_MAX || f.ambiguous_capabilities ||
        !f.capabilities[pci::msix])
        return false;
    for (unsigned i = 0; i < controller_count; ++i)
        if (controllers[i]->index == index || controllers[i]->physical == bar)
            return false;
    auto* backing = memory::allocate(sizeof(Controller), alignof(Controller));
    if (!backing)
        return false;
    auto* c = new (backing) Controller{};
    controllers[controller_count] = c;
    c->ordinal = controller_count++;
    c->index = index;
    c->physical = bar;
    c->bar_bytes = bytes;
    const bool reserved = pci::reserve_platform_resource(
        index, device::SpaceKind::memory, {bar, bar + bytes}, index + 2, c->resource);
    if (!reserved)
        KLOG(error, "nvme", "BAR ownership refused");
    return reserved;
}

bool retain_readonly(size_t index, uint64_t bar, size_t bytes) {
    if (controller_count == max_controllers ||
        !platform::azw_n100::retained_nvme(index, bar, bytes))
        return false;
    for (unsigned i = 0; i < controller_count; ++i)
        if (controllers[i]->index == index || controllers[i]->physical == bar)
            return false;
    auto* backing = memory::allocate(sizeof(Controller), alignof(Controller));
    if (!backing)
        return false;
    auto* c = new (backing) Controller{};
    c->index = index;
    c->physical = bar;
    c->bar_bytes = bytes;
    c->physical_readonly = true;
    c->ordinal = controller_count;
    controllers[controller_count++] = c;
    return true;
}

bool enroll(iommu::Engine* engines, size_t count, const iommu::TakeoverPlan& plan,
            pci::Config config) {
    for (unsigned i = 0; i < controller_count; ++i) {
        auto& c = *controllers[i];
        const auto& inv = pci::platform_inventory();
        const auto& f = inv.functions[c.index];
        iommu::ReservedMemory reserved[8];
        size_t reserved_count = 0;
        const auto route =
            c.physical_readonly
                ? iommu::inspect_intel_route(acpi::platform().io, inv, config, c.index, c.source,
                                             reserved, 8, reserved_count)
                : iommu::resolve(acpi::platform().io, inv, config, c.index, c.source);
        if (!pci::verify_catalog_path(pci::platform_catalog(), inv, config,
                                      pci::platform_catalog().epoch, c.index + 1) ||
            route != iommu::ScopeError::none || reserved_count)
            return false;
        for (size_t u = 0; u < count; ++u) {
            const auto& s = plan.unit(u)->scope;
            if (s.registers == c.source.registers && s.segment == c.source.segment &&
                s.vendor == c.source.vendor && plan.covers(u, c.source.requester)) {
                if (c.engine)
                    return false;
                c.engine = &engines[u];
            }
        }
        if (!c.engine || !c.engine->attach(c.domain, c.source, dma_leaf_pages) ||
            !c.engine->block(c.domain))
            return false;
        const auto& fw = acpi::platform().io;
        const auto* ecam =
            pci::ecam_for_bus(fw.ecam, fw.ecam_count, f.address.segment, f.address.bus);
        uint64_t address;
        if (!ecam || !pci::ecam_address(*ecam, f.address, 0, 4, address))
            return false;
        c.config = memory::map_device({address}, 1);
        c.mmio = memory::map_device({c.physical}, c.bar_bytes / 4096);
        if (!c.config.base || !c.mmio.base ||
            !capability(uint64_t(read(c, 0)) | uint64_t(read(c, 4)) << 32, read(c, 8), c.bar_bytes,
                        c.capability))
            return false;
    }
    return true;
}

bool start() {
    for (unsigned i = 0; i < controller_count; ++i) {
        auto& c = *controllers[i];
        unsigned stage = 1;
        bool okay = acquire(c);
        if (okay) {
            stage = 2;
            okay = initialize(c);
        }
        if (okay) {
            stage = 3;
            okay = start_io(c);
        }
        if (okay) {
            stage = 4;
            okay = publish_devices(c);
        }
        if (!okay) {
            contain();
            KLOG(error, "nvme",
                 "startup refused controller=%u stage=%u CC=%x CSTS=%x; backing retained",
                 uint64_t(i), uint64_t(stage), uint64_t(read(c, 0x14)), uint64_t(read(c, 0x1c)));
            return false;
        }
        c.power = {&c, [](void* p) { return stop(*static_cast<Controller*>(p)); }};
        if (!power::add_controller(c.power)) {
            contain();
            return false;
        }
    }
    return true;
}

void contain(iommu::Engine* engine) {
    for (unsigned i = 0; i < controller_count; ++i) {
        auto& c = *controllers[i];
        if (engine && c.engine != engine)
            continue;
        {
            LockedIrq guard(c.state);
            __atomic_store_n(&c.failed, true, __ATOMIC_RELEASE);
            device::Stamp stamp;
            c.lifetime.revoke(stamp);
            if (c.config.base) {
                const auto& f = pci::platform_inventory().functions[c.index];
                auto* cfg = static_cast<volatile uint8_t*>(c.config.base);
                auto* msi =
                    reinterpret_cast<volatile uint16_t*>(cfg + f.capabilities[pci::msix] + 2);
                *msi = *msi | (1u << 14);
                auto* command = reinterpret_cast<volatile uint16_t*>(cfg + 4);
                *command = *command & ~4u;
                if ((*command & 4) || !(*msi & (1u << 14)))
                    debug::panic("nvme", "containment readback failed; DMA retained");
            }
        }
        for (auto& q : c.io) {
            __atomic_add_fetch(&q.sequence, uint64_t(1), __ATOMIC_RELEASE);
            q.event.wake_all();
        }
        const auto namespaces = __atomic_load_n(&c.namespace_count, __ATOMIC_ACQUIRE);
        for (unsigned n = 0; n < namespaces; ++n)
            notify(c.namespaces[n]);
    }
}

bool owns_engine(const iommu::Engine& engine) {
    for (unsigned i = 0; i < controller_count; ++i)
        if (controllers[i]->engine == &engine)
            return true;
    return false;
}

uint64_t interrupt_count() {
    uint64_t count = 0;
    for (unsigned i = 0; i < controller_count; ++i)
        for (unsigned q = 0; q < controllers[i]->queue_count; ++q)
            count += __atomic_load_n(&controllers[i]->io[q].interrupts, __ATOMIC_ACQUIRE);
    return count;
}

bool interrupt_placement(uint64_t& observed, uint64_t& configured) {
    observed = configured = 0;
    for (unsigned i = 0; i < controller_count; ++i)
        for (unsigned n = 0; n < controllers[i]->queue_count; ++n) {
            const auto& q = controllers[i]->io[n];
            const auto seen = __atomic_load_n(&q.interrupt_cpus, __ATOMIC_ACQUIRE);
            const auto expected = uint64_t(1) << q.cpu;
            observed |= seen;
            configured |= expected;
            if (seen & ~expected)
                return false;
        }
    return true;
}

bool fault(iommu::Engine& engine, uint16_t requester) {
    for (unsigned i = 0; i < controller_count; ++i)
        if (controllers[i]->engine == &engine && controllers[i]->source.requester == requester) {
            // Current containment is unit-scoped and retains every affected owner.
            contain(&engine);
            return true;
        }
    return false;
}
}

#if TUNIX_NVME_TEST
namespace kernel::nvme {
void deny_staging(bool deny) {
    for (unsigned i = 0; i < detail::controller_count; ++i)
        __atomic_store_n(&detail::controllers[i]->deny_staging, deny, __ATOMIC_RELEASE);
}

void inject_bad_completion() {
    if (detail::controller_count)
        __atomic_store_n(&detail::controllers[0]->corrupt_completion, true, __ATOMIC_RELEASE);
}

bool inject_dma_fault(bool command) {
    if (!detail::controller_count)
        return false;
    auto& c = *detail::controllers[0];
    for (unsigned n = 0; n < c.queue_count; ++n) {
        auto& q = c.io[n];
        for (unsigned cid = 0; cid < (command ? 1 : q.depth); ++cid) {
            iommu::Engine::Completion token;
            bool okay;
            {
                detail::Lock lock(c.engine->submission_mutex());
                const auto at = command ? q.iova : q.iova + (3 + cid * detail::slot_pages) * 4096;
                okay = c.engine->unmap(c.domain, at, &token);
            }
            if (!okay || !c.engine->wait(token))
                return false;
        }
    }
    return true;
}

bool contained() {
    if (!detail::controller_count)
        return false;
    const auto& c = *detail::controllers[0];
    return detail::failed(c) && c.admin.dma.base && c.io[0].dma.base &&
           !(*reinterpret_cast<volatile uint16_t*>(uintptr_t(c.config.base) + 4) & 4);
}
}
#endif
