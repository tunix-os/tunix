// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/iommu_platform.hpp>
#include <kernel/acpi_runtime.hpp>
#include <kernel/console.hpp>
#include <kernel/pci_transport.hpp>

namespace kernel::iommu {
namespace {
struct Owner {
    size_t unit = SIZE_MAX;
    uint16_t requester = 0;
};

bool resolve_routes(const TakeoverPlan& plan, Owner* routes) {
    const auto& platform = acpi::platform();
    if (!platform.io_apic_count)
        return false;
    for (size_t i = 0; i < platform.io_apic_count; ++i) {
        Owner owner{};
        for (size_t u = 0; u < plan.count(); ++u) {
            uint16_t candidate;
            uint8_t flags;
            const auto& scope = plan.unit(u)->scope;
            const auto id = platform.io_apics[i].id;
            const auto result = inspect_ioapic(platform.io, scope, id, candidate, flags,
                                               &pci::platform_inventory());
            if (result == ScopeError::none && !plan.accepts_ioapic(scope, id, candidate, flags))
                return false;
            if (result == ScopeError::none && owner.unit == SIZE_MAX)
                owner = {u, candidate};
            else if (result != ScopeError::absent)
                return false;
        }
        if (owner.unit == SIZE_MAX)
            return false;
        for (size_t previous = 0; previous < i; ++previous) {
            const auto& peer = routes[previous];
            if (peer.unit == owner.unit && peer.requester == owner.requester)
                return false;
        }
        routes[i] = owner;
    }
    return true;
}
}

bool preflight_interrupt_routes(const TakeoverPlan& plan) {
    auto* routes =
        static_cast<Owner*>(memory::allocate_zeroed(acpi::platform().io_apic_count, sizeof(Owner)));
    const bool resolved = routes && resolve_routes(plan, routes);
    memory::deallocate(routes);
    return resolved;
}

bool initialize_interrupts(Engine* engines, size_t count, const TakeoverPlan& plan,
                           bool runtime_paused) {
    const auto& platform = acpi::platform();

    struct Routing {
        Owner* sources = nullptr;
        Engine* engines = nullptr;
    };

    static Routing routing;
    if (routing.engines || count != plan.count())
        return false;
    routing.sources =
        static_cast<Owner*>(memory::allocate_zeroed(platform.io_apic_count, sizeof(Owner)));
    if (!routing.sources || !resolve_routes(plan, routing.sources)) {
        memory::deallocate(routing.sources);
        routing.sources = nullptr;
        return false;
    }
    routing.engines = engines;
    auto* ioapic = &engines[routing.sources[0].unit];
    if (!irq::finish_self_tests() || (!runtime_paused && !acpi::pause_runtime_delivery()) ||
        !irq::remapping_quiescent()) {
        return false;
    }
    // Linux setup_irq_remapping selects one IRTE destination format across
    // all DRHDs, subject to the firmware x2APIC opt-out.
    bool extended = x86::current_cpu().x2apic_mode && platform.io.dmar.length >= 48 &&
                    !(platform.io.dmar.bytes[37] & 2);
    for (size_t u = 0; u < count; ++u)
        extended = extended && engines[u].supports_extended_interrupts();
    for (size_t u = 0; u < count; ++u) {
        size_t n = 0;
        for (size_t i = 0; i < platform.io_apic_count; ++i)
            n += routing.sources[i].unit == u;
        auto* sources = n ? static_cast<Engine::IoApicSource*>(
                                memory::allocate_zeroed(n, sizeof(Engine::IoApicSource)))
                          : nullptr;
        if (n && !sources)
            return false;
        size_t used = 0;
        for (size_t i = 0; i < platform.io_apic_count; ++i)
            if (routing.sources[i].unit == u)
                sources[used++] = {routing.sources[i].requester, irq::controller_pins(i)};
        const bool enabled = engines[u].enable_interrupts(sources, used, extended);
        memory::deallocate(sources);
        if (!enabled) {
            return false;
        }
    }
    if (!irq::install_remapper(
            [](void* p, size_t index, unsigned pin, uint32_t dest, uint8_t vector, bool level,
               irq::PreparedRoute& entry) {
                const auto& routing = *static_cast<Routing*>(p);
                const auto& route = routing.sources[index];
                return routing.engines[route.unit].prepare_ioapic(route.requester, pin, dest,
                                                                  vector, level, entry);
            },
            &routing, ioapic->vendor() == Vendor::amd)) {
        console::write("iommu: interrupt transition failed\n");
        return false;
    }
    if (!acpi::resume_runtime_delivery()) {
        return false;
    }
    console::write(
        ioapic->vendor() == Vendor::intel
            ? "iommu: interrupt remapping active; CFIS=0 compatibility blocking requested\n"
            : "iommu: AMD interrupt remapping active; default-deny per-source tables\n");
    return true;
}

}
