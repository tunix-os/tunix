// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include <kernel/pci_resource_plan.hpp>
#include <kernel/dmar_handoff.hpp>
#include <new>
#include <kernel/smp.hpp>

namespace kernel::nvme::detail {
Controller** controllers;
unsigned controller_count;

namespace {
// Reserve address space for one queue per CPU. Identify and Set Features
// determine the number of queues and DMA pages actually backed.
device::DeviceLimits queue_limits() {
    const unsigned queues = smp::online_count();
    const uint64_t bytes = (4 + uint64_t(queues) * queue_budget_pages(list_pages(max_transfer) +
                                                                      max_transfer / page_bytes)) *
                           4096;
    return {bytes - 4096, {4096, bytes}, queues + 2, queues + 1, 3};
}

Controller* register_controller(size_t index, uint64_t bar, size_t bytes) {
    const auto& inventory = pci::platform_inventory();
    if (index >= inventory.count || controller_count >= inventory.count)
        return nullptr;
    for (unsigned i = 0; i < controller_count; ++i)
        if (controllers[i]->index == index || controllers[i]->physical == bar)
            return nullptr;
    if (!controllers)
        controllers = static_cast<Controller**>(
            memory::allocate_zeroed(inventory.count, sizeof(Controller*), alignof(Controller*)));
    if (!controllers)
        return nullptr;
    auto* backing = memory::allocate(sizeof(Controller), alignof(Controller));
    if (!backing)
        return nullptr;
    auto* c = new (backing) Controller{};
    c->index = index;
    c->physical = bar;
    c->bar_bytes = bytes;
    c->ordinal = controller_count;
    controllers[controller_count++] = c;
    return c;
}

bool review(void* p, uint64_t record, const pci::Function& f, const pci::CatalogRecord&,
            const device::GroupAuthority&, const device::DeviceLimits&, bool exposed,
            device::UnitIdentity& unit) {
    auto& c = *static_cast<Controller*>(p);
    if (!exposed || record != c.index + 1 || !device::matches(c.policy, f) ||
        !c.engine->covers(pci::platform_catalog().epoch, f.address.segment, c.source.requester) ||
        c.domain.attached ||
        (*reinterpret_cast<volatile uint16_t*>(static_cast<uint8_t*>(c.config.base) + 4) & 4) ||
        !pci::platform_resources().owns_memory(c.index + 2, {c.physical, c.physical + c.bar_bytes}))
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
    if (!pages || c.next_iova > c.policy.limits.iova.end ||
        uint64_t(pages) * 4096 > c.policy.limits.iova.end - c.next_iova)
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
        if (!memory::query({uintptr_t(allocation.base) + uint64_t(page) * 4096}, mapping))
            return false;
        iommu::Engine::Completion token;
        bool submitted;
        {
            Lock lock(c.engine->submission_mutex());
            submitted = c.engine->map(c.domain, iova + uint64_t(page) * 4096,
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
        return iommu::dmar::retained_nvme(c.index, c.physical, c.bar_bytes);
    const auto& catalog = pci::platform_catalog();
    device::GroupAuthority authority{catalog.epoch, 0x4e564d45, catalog.records[c.index].group,
                                     &c.policy, c.policy.limits};
    return device::initialize_platform_group_claims() &&
           device::platform_group_claims().acquire(authority, c.index + 1, c.policy.limits,
                                                   {&c, review}, c.lifetime,
                                                   c.group) == device::AdmissionError::none;
}
}

namespace kernel::nvme {
using namespace detail;

bool claim(size_t index, uint64_t bar, size_t bytes) {
    const auto& inventory = pci::platform_inventory();
    if (index >= inventory.count || !bar || !bytes || ((bar | bytes) & 4095) ||
        bar > UINT64_MAX - bytes ||
        !pci::platform_resources().owns_memory(index + 2, {bar, bar + bytes}))
        return false;
    const auto& f = inventory.functions[index];
    if ((f.class_revision >> 8) != 0x010802 || (f.header & 0x7f) || f.ambiguous_capabilities ||
        !f.capabilities[pci::msix])
        return false;
    auto* c = register_controller(index, bar, bytes);
    if (!c)
        return false;
    c->region = {0, bytes, 0, true};
    const uint8_t revision = f.class_revision;
    c->policy = {0x4e564d450001, f.vendor, f.device_id,
                 0x010802,       revision, revision,
                 &c->region,     1,        "kernel NVMe queues and measured register aperture",
                 queue_limits()};
    return device::valid_policy(c->policy);
}

bool retain_readonly(size_t index, uint64_t bar, size_t bytes) {
    if (!iommu::dmar::retained_nvme(index, bar, bytes))
        return false;
    auto* c = register_controller(index, bar, bytes);
    if (!c)
        return false;
    c->policy.limits = queue_limits();
    c->physical_readonly = true;
    return true;
}

bool enroll(iommu::Engine* engines, size_t count, const iommu::TakeoverPlan& plan,
            pci::Config config) {
    for (unsigned i = 0; i < controller_count; ++i) {
        auto& c = *controllers[i];
        const auto& inv = pci::platform_inventory();
        const auto& f = inv.functions[c.index];
        const auto route =
            iommu::resolve_unreserved(acpi::platform().io, inv, config, c.index, c.source);
        if (!pci::verify_catalog_path(pci::platform_catalog(), inv, config,
                                      pci::platform_catalog().epoch, c.index + 1) ||
            route != iommu::ScopeError::none)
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
        if (!c.engine ||
            !c.engine->attach(c.domain, c.source,
                              (c.policy.limits.iova.end + (1u << 21) - 1) >> 21) ||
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
        const auto queues = __atomic_load_n(&c.queue_count, __ATOMIC_ACQUIRE);
        for (unsigned n = 0; n < queues; ++n) {
            auto& q = c.io[n];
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

bool interrupt_placement(x86::CpuBitmap& observed, x86::CpuBitmap& configured) {
    if (!observed.configure(smp::online_count()) || !configured.configure(smp::online_count()))
        return false;
    for (unsigned i = 0; i < controller_count; ++i)
        for (unsigned n = 0; n < controllers[i]->queue_count; ++n) {
            const auto& q = controllers[i]->io[n];
            configured.set(q.cpu);
            if (__atomic_load_n(&q.interrupts, __ATOMIC_ACQUIRE))
                observed.set(q.cpu);
            if (__atomic_load_n(&q.misrouted, __ATOMIC_ACQUIRE))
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
        for (unsigned cid = 0; cid < (command ? 1 : q.layout.depth); ++cid) {
            iommu::Engine::Completion token;
            bool okay;
            {
                detail::Lock lock(c.engine->submission_mutex());
                const auto at = command ? q.iova
                                        : q.iova + (q.layout.staging_page +
                                                    list_pages(c.identity.transfer_bytes) +
                                                    cid * c.slot_pages) *
                                                       uint64_t(page_bytes);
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
    return detail::failed(c) && c.admin.dma.base && c.io && c.io[0].dma.base &&
           !(*reinterpret_cast<volatile uint16_t*>(uintptr_t(c.config.base) + 4) & 4);
}
}
#endif
