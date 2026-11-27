#include <kernel/iommu_platform.hpp>
#include <kernel/acpi_runtime.hpp>
#include <kernel/console.hpp>

namespace kernel::iommu {
bool initialize_interrupts(Engine* engines, size_t count, const TakeoverPlan& plan, bool runtime_paused) {
    const auto& platform = acpi::platform();
    struct Owner {
        Engine* engine;
        uint16_t requester;
    };
    // Published through install_remapper for the lifetime of the boot.
    static Owner routes[acpi::Platform::max_io_apics];
    static bool attempted;
    if (attempted || !platform.io_apic_count || count != plan.count())
        return false;
    attempted = true;
    for (size_t i = 0; i < platform.io_apic_count; ++i) {
        Owner owner{};
        for (size_t u = 0; u < count; ++u) {
            uint16_t candidate;
            const auto result = resolve_ioapic(platform.io, plan.unit(u)->scope,
                                               platform.io_apics[i].id, candidate);
            if (result == ScopeError::none && !owner.engine)
                owner = {&engines[u], candidate};
            else if (result != ScopeError::absent)
                return false;
        }
        if (!owner.engine)
            return false;
        for (size_t previous = 0; previous < i; ++previous) {
            const auto& peer = routes[previous];
            if (peer.engine == owner.engine &&
                (peer.requester == owner.requester || owner.engine->vendor() == Vendor::intel))
                return false;
        }
        routes[i] = owner;
    }
    auto* ioapic = routes[0].engine;
    if (!irq::finish_self_tests() || (!runtime_paused && !acpi::pause_runtime_delivery()) ||
        !irq::remapping_quiescent()) {
        return false;
    }
    for (size_t u = 0; u < count; ++u) {
        uint16_t sources[acpi::Platform::max_io_apics];
        size_t used = 0;
        for (size_t i = 0; i < platform.io_apic_count; ++i)
            if (routes[i].engine == &engines[u])
                sources[used++] = routes[i].requester;
        if (!engines[u].enable_interrupts(sources, used)) {
            return false;
        }
    }
    if (!irq::install_remapper(
            [](void* p, size_t index, unsigned pin, uint32_t dest, uint8_t vector, bool level,
               irq::PreparedRoute& entry) {
                const auto& route = static_cast<Owner*>(p)[index];
                return route.engine->prepare_ioapic(route.requester, pin, dest, vector, level, entry);
            },
            routes, ioapic->vendor() == Vendor::amd)) {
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
