#include <kernel/iommu_platform.hpp>
#include <kernel/acpi_runtime.hpp>
#include <kernel/console.hpp>

namespace kernel::iommu {
bool initialize_interrupts(Engine* engines, size_t count, const TakeoverPlan& plan, bool runtime_paused) {
    const auto& platform = acpi::platform();
    Engine* ioapic = nullptr;
    uint16_t source = 0;
    if (platform.io_apic_count != 1 || count != plan.count()) {
        return false;
    }
    for (size_t u = 0; u < count; ++u) {
        uint16_t candidate;
        const auto result =
            resolve_ioapic(platform.io, plan.unit(u)->scope, platform.io_apics[0].id, candidate);
        if (result == ScopeError::none) {
            if (ioapic) {
                return false;
            }
            ioapic = &engines[u];
            source = candidate;
        } else if (result != ScopeError::absent) {
            return false;
        }
    }
    if (!ioapic || !irq::finish_self_tests() || (!runtime_paused && !acpi::pause_runtime_delivery()) ||
        !irq::remapping_quiescent()) {
        return false;
    }
    for (size_t u = 0; u < count; ++u) {
        if (!engines[u].enable_interrupts(&engines[u] == ioapic ? &source : nullptr)) {
            return false;
        }
    }
    if (!irq::install_remapper(
            [](void* p, unsigned pin, uint32_t dest, uint8_t vector, bool level,
               irq::PreparedRoute& entry) {
                return static_cast<Engine*>(p)->prepare_ioapic(pin, dest, vector, level, entry);
            },
            ioapic, ioapic->vendor() == Vendor::amd)) {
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
