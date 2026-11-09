#include <kernel/iommu_platform.hpp>
#include <kernel/iommu_survey.hpp>
#include <kernel/platform/azw_n100.hpp>
#include <kernel/clock.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/ahci.hpp>
#include <kernel/storage_faults.hpp>
#include <kernel/nvme.hpp>
#include <kernel/usb/xhci.hpp>
#include <kernel/platform/q35.hpp>
#include <kernel/device_runtime.hpp>
#include <kernel/device_provider.hpp>
#include <kernel/nic_policy.hpp>
#include <kernel/rtl8169_policy.hpp>
#include <kernel/pci_laboratory.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/fw_cfg.hpp>
#include <kernel/debug.hpp>
#include <kernel/x86_io.hpp>

namespace kernel::iommu {
namespace {
constexpr size_t max_units = 2;
constinit Engine engines[max_units];
constinit TakeoverPlan takeover;
constinit Domain domains[2];
constinit memory::DeviceMapping device_mmio[2];
size_t bindings;
constinit pci::EcamTransport transport{nullptr, 0};
size_t count;
bool success;
bool physical_n100;

struct FaultConsumer {
    Engine* engine;
    irq::Message message;
    thread::Completion event;
};

constinit FaultConsumer intake[max_units]{};

void fault_irq(void* p) {
    auto& state = *static_cast<FaultConsumer*>(p);
    state.engine->begin_fault_intake();
    state.engine->mask_fault_interrupt();
    state.event.signal();
}

void fault_worker(void* p) {
    thread::verify_migratable_worker("platform-fault");
    auto& state = *static_cast<FaultConsumer*>(p);
    for (;;) {
        state.event.wait();
        state.event.reset();
        const auto intake = state.engine->begin_fault_intake();
        Fault records[16];
        size_t count = 0;
        bool overflow = false;
        const bool valid = state.engine->faults(records, 16, count, &overflow);
        KLOG(error, "iommu", "normal runtime fault valid=%u count=%u overflow=%u", uint64_t(valid),
             uint64_t(count), uint64_t(overflow));
        bool owned = valid;
        for (size_t i = 0; i < count; ++i) {
            KLOG(error, "iommu", "fault requester=%x address=%x reason=%u write=%u",
                 uint64_t(records[i].requester), records[i].address, uint64_t(records[i].reason),
                 uint64_t(records[i].write));
            owned &= block::fault(*state.engine, records[i].requester);
        }
        if (!owned || (overflow && !block::owns_engine(*state.engine))) {
            block::contain();
            debug::panic("iommu", "unexpected platform traffic; protection and backing retained");
        }
        if (overflow) {
            block::contain(state.engine);
            state.engine->end_fault_intake(intake);
            KLOG(error, "iommu", "kernel unit overflow; DMA retained, engine stays protected");
            return; // Lost fault ownership: keep unit fault source masked.
        }
        state.engine->end_fault_intake(intake);
        if (!state.engine->unmask_fault_interrupt()) {
            block::contain();
            debug::panic("iommu", "fault rearm failed; backing retained");
        }
        if (state.engine->fault_pending() || state.engine->fault_intake_active())
            fault_irq(&state);
    }
}

void initialize(void*) {
    const auto& io = acpi::platform().io;
    transport = {io.ecam, io.ecam_count};
    const pci::Config config{&transport, pci::EcamTransport::read, 4096};
    const auto& inventory = pci::platform_inventory();
    if (physical_n100) {
        if (!platform::azw_n100::prepare_handoff(takeover, config))
            return;
    } else {
        // Admission above proves the bounded virtual platform. Claim complete
        // reviewed extents before quiescing/probing any candidate.
        if (!pci::acquire_boot_resources(inventory)) {
            return;
        }
        Q35Handoff handoff{config, &inventory, &io, &takeover, false};
        if (!takeover.prepare(io, pci::platform_discovery(), pci::platform_catalog(), config) ||
            !takeover.count() || takeover.count() > max_units) {
            KLOG(error, "iommu", "takeover planning refused");
            return;
        }
        for (size_t i = 0; i < takeover.count(); ++i) {
            if (takeover.unit(i)->state != TakeoverState::planned) {
                KLOG(error, "iommu", "unit=%u planning refused reason=%u", uint64_t(i),
                     uint64_t(takeover.unit(i)->refusal));
                return;
            }
        }
        // All requesters are accounted for before touching any engine. From this
        // point failures retain state and stop; there is no partial fallback.
        for (size_t i = 0; i < takeover.count(); ++i) {
            if (!takeover.quiesce(i, {&handoff, q35_handoff_platform, q35_handoff_function})) {
                KLOG(error, "iommu", "unit=%u handoff refused", uint64_t(i));
                return;
            }
        }
    }
    for (size_t i = 0; i < takeover.count(); ++i) {
        if (!engines[i].initialize(takeover, i)) {
            return;
        }
    }
    count = takeover.count();
    Engine* owners[2]{};
    const pci::Function* functions[2]{};
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        if (physical_n100 ? (!TUNIX_N100_NIC || !device::matches(device::nic::rtl8169_policy, f))
                          : !device::nic::reviewed(f)) {
            continue;
        }
        Scope source;
        const auto* provider = device::reviewed_provider(f);
        ReservedMemory reserved[8];
        size_t reserved_count = 0;
        const auto route = physical_n100 ? inspect_intel_route(io, inventory, config, i, source,
                                                               reserved, 8, reserved_count)
                                         : resolve(io, inventory, config, i, source);
        if (bindings == 2 || !provider || route != ScopeError::none || reserved_count) {
            return;
        }
        for (size_t u = 0; u < count; ++u) {
            const auto& scope = takeover.unit(u)->scope;
            if (scope.registers == source.registers && scope.segment == source.segment &&
                scope.vendor == source.vendor && takeover.covers(u, source.requester)) {
                if (owners[bindings]) {
                    return;
                }
                owners[bindings] = &engines[u];
            }
        }
        auto* engine = owners[bindings];
        if (!engine || !engine->attach(domains[bindings], source) ||
            !engine->block(domains[bindings])) {
            return;
        }
        uint64_t physical;
        if (!provider->register_address(f, physical))
            return;
        device_mmio[bindings] = memory::map_device({physical}, provider->kernel_pages);
        if (!device_mmio[bindings].base) {
            return;
        }
        functions[bindings++] = &f;
    }
    if (TUNIX_NVME_BOOT && !nvme::enroll(engines, count, takeover, config)) {
        KLOG(error, "iommu", "NVMe enrollment refused");
        return;
    }
    if (TUNIX_AHCI_BOOT && !ahci::enroll(engines, count, takeover, config)) {
        return;
    }
    if ((TUNIX_USB_START_TEST || TUNIX_USB_BOOT) &&
        ((bindings && !physical_n100) ||
         !usb::xhci::enroll(engines, count, takeover, config, physical_n100)))
        return;
    // AMD interrupt tables are provisioned for the boot-enrolled DMA domains.
    // Complete enrollment before making any remapped IRQ source visible.
    if (!initialize_interrupts(engines, count, takeover, physical_n100)) {
        return;
    }
    if (bindings && !device::initialize(owners, domains, io, functions, device_mmio, bindings)) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        if (device::owns_engine(engines[i])) {
            continue; // Grant runtime owns attributed faults and containment.
        }
        auto& state = intake[i];
        state.engine = &engines[i];
        if (!irq::create_message(state.message, fault_irq, &state) ||
            !thread::create(fault_worker, &state) ||
            !engines[i].configure_fault_interrupt(state.message.vector,
                                                  x86::current_cpu().apic_id.value)) {
            return;
        }
        if (engines[i].fault_pending()) {
            fault_irq(&state);
        }
    }
    if (TUNIX_NVME_BOOT && !nvme::start()) {
        block::contain();
        return;
    }
    if (TUNIX_NVME_TEST)
        nvme::test();
    if (TUNIX_NVME_READ_TEST)
        nvme::read_test();
    if (TUNIX_AHCI_BOOT && !ahci::start()) {
        block::contain();
        return;
    }
    if (TUNIX_AHCI_TEST) {
        ahci::test();
    }
    if ((TUNIX_USB_START_TEST || TUNIX_USB_BOOT) && !usb::xhci::startup_test())
        return;
    success = transport.release();
    if (success) {
        KLOG(info, "iommu",
             "normal runtime ready units=%u DMA=default-deny IRQ=remapped grants=0 bindings=%u",
             uint64_t(count), uint64_t(bindings));
    }
}
}

bool initialize_platform() {
    const auto& io = acpi::platform().io;
    if (!io.dmar.length && !io.ivrs.length) {
        return true; // No unit advertised; ordinary boot needs no DMA authority.
    }
#if TUNIX_DIAGNOSTIC_BOOT
    platform::azw_n100::report_handoff_obligations(io);
#endif
    // Probe this emulator-specific port only under the reviewed KVM profile.
    // Hypervisor discovery is read-only and does not touch physical I/O ports.
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    const bool hypervisor = c & (1u << 31);
    bool kvm = hypervisor;
    if (kvm) {
        asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x40000000), "c"(0));
        // QEMU's default KVM CPUID signature, in EBX/ECX/EDX order.
        kvm = b == 0x4b4d564b && c == 0x564b4d56 && d == 0x4d;
    }
    if (!hypervisor && TUNIX_N100_HANDOFF &&
        platform::azw_n100::matches_inventory(pci::platform_inventory())) {
        physical_n100 = true;
    }
    if (!kvm && !physical_n100) {
        KLOG(warning, "iommu",
             "activation refused: no reviewed KVM platform; physical handoff unqualified");
        return true;
    }
    if (!physical_n100) {
        // fw_cfg is read once at boot; no IRQ/device path shares its selector.
        const firmware::FwCfg fw{
            nullptr,
            [](void*, uint16_t key) {
                asm volatile("outw %0,%1" : : "a"(key), "Nd"(uint16_t(0x510)) : "memory");
            },
            [](void*) { return x86::in8(0x511); }};
        if (!firmware::q35_iommu_profile(fw)) {
            KLOG(warning, "iommu", "activation refused: no reviewed platform handoff profile");
            return true;
        }
        if (!TUNIX_ACPI_HARDWARE ||
            pci::platform_discovery().state != pci::DiscoveryState::complete ||
            !pci::platform_resources().ready() || io.ecam_count != 1 ||
            !q35_supported(pci::platform_inventory(), false)) {
            KLOG(warning, "iommu",
                 "activation refused: incomplete or unsupported platform ownership");
            return true;
        }
    }
    auto* task = thread::create(initialize, nullptr, {0});
    if (!task) {
        return false;
    }
    {
        x86::IrqGuard restore;
        x86::enable_interrupts();
        while (!thread::finished(*task)) {
            if (!thread::run_one()) {
                x86::pause();
            }
        }
    }
    return thread::reap(*task) && success;
}

bool platform_dma_active() {
    if (!success || !count) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!engines[i].healthy()) {
            return false;
        }
    }
    return true;
}

bool platform_interrupts_active() {
    if (!platform_dma_active()) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!engines[i].interrupt_remapping_active()) {
            return false;
        }
    }
    return true;
}
}
