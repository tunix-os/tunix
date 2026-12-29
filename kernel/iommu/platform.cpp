// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/iommu_platform.hpp>
#include <kernel/iommu_survey.hpp>
#include <kernel/dmar_handoff.hpp>
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <new>
#include <kernel/device_ownership.hpp>
#include <kernel/ahci.hpp>
#include <kernel/storage_faults.hpp>
#include <kernel/nvme.hpp>
#include <kernel/usb/xhci.hpp>
#include <kernel/q35_handoff.hpp>
#include <kernel/device_runtime.hpp>
#include <kernel/intel_display.hpp>
#include <kernel/retained_display.hpp>
#include "../proc/user_internal.hpp"
#include <kernel/device_provider.hpp>
#include <kernel/pci_laboratory.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/pci_resource_plan.hpp>
#include <kernel/fw_cfg.hpp>
#include <kernel/debug.hpp>
#include <kernel/x86_io.hpp>

namespace kernel::iommu {
namespace {
// A 512-page arena starting at IOVA 4096 needs a second translation leaf.
static_assert(Domain::leaves_for_end(0) == 0);
static_assert(Domain::leaves_for_end(512 * 4096) == 1);
static_assert(Domain::leaves_for_end(513 * 4096) == 2);
static_assert(Domain::leaves_for_end(UINT64_MAX) == (1ull << 43));

Engine* engines;
constinit TakeoverPlan takeover;
constinit OwnedArray<Domain> domains;
constinit OwnedArray<memory::DeviceMapping> device_mmio;
size_t bindings;
constinit pci::EcamTransport transport{nullptr, 0};
size_t count;
bool success;
bool native_dmar, physical_amd;

struct FaultConsumer {
    OwnedArray<Fault> records;
    Engine* engine;
    irq::Message message;
    thread::Completion event;
};

FaultConsumer* intake;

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
        auto& records = state.records;
        size_t count = 0;
        bool overflow = false;
        const bool valid = state.engine->faults(records.data, records.size, count, &overflow);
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

// Called only after USB enrollment, default-deny DMA and interrupt remapping.
bool enable_usb_path(Engine& engine, pci::Config config, size_t index) {
    const auto& inventory = pci::platform_inventory();
    const auto& catalog = pci::platform_catalog();
    if (index >= inventory.count ||
        !pci::verify_catalog_path(catalog, inventory, config, catalog.epoch, index + 1))
        return false;
    const auto& endpoint = inventory.functions[index];
    const auto* record = catalog.lookup(catalog.epoch, index + 1);
    if (!record || !engine.covers(catalog.epoch, endpoint.address.segment, record->requester))
        return false;
    const auto& fw = acpi::platform().io;
    for (size_t child = index; inventory.functions[child].parent != SIZE_MAX;) {
        const size_t i = inventory.functions[child].parent;
        if (i >= child)
            return false;
        const auto& bridge = inventory.functions[i];
        const auto* port = catalog.lookup(catalog.epoch, i + 1);
        uint64_t address;
        auto* ecam =
            pci::ecam_for_bus(fw.ecam, fw.ecam_count, bridge.address.segment, bridge.address.bus);
        if (!port || (port->pcie_type != 4 && port->pcie_type != 5 && port->pcie_type != 6) ||
            (bridge.header & 0x7f) != 1 || (bridge.class_revision >> 8) != 0x060400 ||
            !device::owns_resource({device::SpaceKind::configuration, bridge.address.segment},
                                   {port->requester, uint64_t(port->requester) + 1}, i + 2) ||
            !ecam || !pci::ecam_address(*ecam, bridge.address, 0, 4, address))
            return false;
        auto map = memory::map_device({address}, 1);
        if (!map.base)
            return false;
        auto& command = *reinterpret_cast<volatile uint16_t*>(uintptr_t(map.base) + 4);
        const uint16_t old = command;
        if (old != UINT16_MAX && (old & 6) == 2)
            command = old | 4;
        const bool forwards = old != UINT16_MAX && (old & 2) && command == (old | 4);
        if (!memory::unmap_device(map) || !forwards)
            return false;
        child = i;
    }
    return true;
}

void initialize(void*) {
    const auto& io = acpi::platform().io;
    transport = {io.ecam, io.ecam_count};
    const pci::Config config{&transport, pci::EcamTransport::read, 4096};
    const auto& inventory = pci::platform_inventory();
    if (native_dmar) {
        if (!iommu::dmar::plan_handoff(takeover, config)) {
            KLOG(warning, "iommu", "VT-d handoff unavailable; firmware retains ownership");
            success = transport.release();
            return;
        }
        if (!iommu::dmar::retire_handoff(takeover, config))
            return;
    } else if (physical_amd) {
        if (!plan_amd_usb(takeover, config)) {
            KLOG(warning, "iommu", "AMD USB handoff unavailable; firmware retains ownership");
            success = transport.release();
            return;
        }
        if (!retire_amd_usb(takeover, config))
            return;
    } else {
        // Admission above proves the bounded virtual platform. Claim complete
        // reviewed extents before quiescing/probing any candidate.
        if (!pci::acquire_boot_resources(inventory)) {
            return;
        }
        Q35Handoff handoff{config, &inventory, &io, &takeover, false};
        if (!takeover.prepare(io, pci::platform_discovery(), pci::platform_catalog(), config) ||
            !takeover.count()) {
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
    // Size boot-long state from resolved remapping units. IRQ callbacks retain
    // pointers into these arrays, so finish allocation before starting any unit.
    const auto units = takeover.count();
    auto* engine_storage = memory::allocate_zeroed(units, sizeof(Engine), alignof(Engine));
    auto* fault_storage =
        memory::allocate_zeroed(units, sizeof(FaultConsumer), alignof(FaultConsumer));
    if (!engine_storage || !fault_storage) {
        memory::deallocate(engine_storage);
        memory::deallocate(fault_storage);
        KLOG(error, "iommu", "cannot allocate state for %u units", uint64_t(units));
        return;
    }
    engines = new (engine_storage) Engine[units]{};
    intake = new (fault_storage) FaultConsumer[units]{};
    if (!Engine::initialize_all(engines, takeover))
        return;
    count = takeover.count();

    struct Candidate {
        size_t index;
        uint64_t physical;
        const device::Provider* provider;
    };

    OwnedArray<Candidate> candidates;
    size_t eligible = 0;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        const auto* provider = device::reviewed_provider(f);
        if (!provider || provider->driver_class == device::DriverClass::diagnostic)
            continue;
        // A provider match describes registers; only a retained handoff
        // permits enrollment. A contained NIC stays unavailable to userspace.
        uint64_t physical;
        if (!provider->register_address(f, physical))
            continue;
        const auto epoch = pci::platform_catalog().epoch;
        const auto* acquired = pci::retained_acquisition(epoch, i + 1);
        const bool retained =
            provider->retained_firmware
                ? provider->retained_firmware(i, physical, provider->register_bytes)
                : acquired && provider->accepts_register_extent(*acquired, physical);
        if (!retained)
            continue;
        if (!candidates.ensure(eligible + 1))
            return;
        candidates[eligible++] = {i, physical, provider};
    }
    // Domains and mappings must remain stable after enrollment. Size their
    // backing before attaching the first eligible requester.
    OwnedArray<Engine*> owners;
    OwnedArray<const pci::Function*> functions;
    if (eligible && (!domains.allocate(eligible) || !device_mmio.allocate(eligible) ||
                     !owners.allocate(eligible) || !functions.allocate(eligible)))
        return;
    for (size_t n = 0; n < eligible; ++n) {
        const auto [i, physical, provider] = candidates[n];
        Scope source;
        const auto route = resolve_unreserved(io, inventory, config, i, source);
        if (route != ScopeError::none) {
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
        const auto& limits = provider->policy->limits;
        const auto leaves = Domain::leaves_for_end(limits.iova.end);
        if (!engine || !device::valid_policy(*provider->policy) || leaves > UINT32_MAX ||
            !engine->attach(domains[bindings], source, unsigned(leaves)) ||
            !engine->block(domains[bindings])) {
            return;
        }
        device_mmio[bindings] = memory::map_device({physical}, provider->kernel_pages);
        if (!device_mmio[bindings].base) {
            return;
        }
        functions[bindings++] = &inventory.functions[i];
    }
    if (TUNIX_NVME_BOOT && !nvme::enroll(engines, count, takeover, config)) {
        KLOG(error, "iommu", "NVMe enrollment refused");
        return;
    }
    if (TUNIX_AHCI_BOOT && !ahci::enroll(engines, count, takeover, config)) {
        return;
    }
    // USB and delegated devices get independent requester domains under the
    // same remapper. Enroll the kernel DMA owner before enabling any routes.
    if ((TUNIX_USB_START_TEST || TUNIX_USB_BOOT) &&
        !usb::xhci::enroll(engines, count, takeover, config)) {
        KLOG(error, "iommu", "xHCI enrollment refused");
        return;
    }
    // AMD interrupt tables are provisioned for the boot-enrolled DMA domains.
    // Complete enrollment before making any remapped IRQ source visible.
    if (!initialize_interrupts(engines, count, takeover, native_dmar || physical_amd)) {
        return;
    }
    if (native_dmar)
        device::intel_display::enroll(engines, takeover, inventory, config);
    const auto& catalog = pci::platform_catalog();
    if (!bindings && device::retained_displays.count() &&
        !user::prepare_service_devices(catalog.epoch, catalog.count,
                                       {.display = device::retained_displays.count()}))
        return;
    if (bindings && !device::initialize(owners.data, domains.data, io, functions.data,
                                        device_mmio.data, bindings)) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        if (device::owns_engine(engines[i])) {
            continue; // Grant runtime owns attributed faults and containment.
        }
        auto& state = intake[i];
        state.engine = &engines[i];
        if (!state.records.allocate(state.engine->fault_record_capacity()) ||
            !irq::create_message(state.message, fault_irq, &state) ||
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
    if ((TUNIX_USB_START_TEST || TUNIX_USB_BOOT) &&
        !usb::xhci::startup_test(config, enable_usb_path)) {
        KLOG(error, "xhci", "protected controller startup or device enumeration failed");
        return;
    }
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
    iommu::dmar::report_handoff_obligations(io);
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
    bool fixture = false;
    if (kvm) {
        // fw_cfg is read once at boot; no IRQ/device path shares its selector.
        const firmware::FwCfg fw{
            nullptr,
            [](void*, uint16_t key) {
                asm volatile("outw %0,%1" : : "a"(key), "Nd"(uint16_t(0x510)) : "memory");
            },
            [](void*) { return x86::in8(0x511); }};
        fixture = firmware::q35_iommu_profile(fw);
    }
    // An explicit emulator fixture supplies its own quiescence callbacks.
    // A hypervisor without that fixture follows ordinary firmware discovery.
    native_dmar = !fixture && io.dmar.length && !io.ivrs.length;
    physical_amd = !fixture && TUNIX_USB_BOOT && io.ivrs.length && !io.dmar.length;
    if (!fixture && !native_dmar && !physical_amd) {
        KLOG(warning, "iommu", "activation refused: no supported remapper handoff");
        return true;
    }
    if (fixture) {
        if (!TUNIX_ACPI_HARDWARE ||
            pci::platform_discovery().state != pci::DiscoveryState::complete ||
            !pci::platform_resources().ready() || !io.ecam_count ||
            !pci::valid_ecam_layout(io.ecam, io.ecam_count) ||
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

#if TUNIX_HARDWARE_SURVEY
void survey_platform() {
    const auto& fw = acpi::platform().io;
    for (size_t i = 0; i < fw.ecam_count; ++i) {
        const auto& window = fw.ecam[i];
        KLOG(info, "survey", "ECAM segment=%u buses=%u..%u bus-zero base=%x",
             uint64_t(window.segment), uint64_t(window.first_bus), uint64_t(window.last_bus),
             window.base);
    }
    if (!fw.ivrs.length && !fw.dmar.length)
        return;

    // Use only copied, structurally validated IVRS records. Keep offsets even
    // when a native revision remains unsupported for ownership transfer.
    const auto& ivrs = fw.ivrs;
    if (ivrs.length)
        KLOG(info, "survey", "IVRS bytes=%u records=%u fully decoded=%u", uint64_t(ivrs.length),
             uint64_t(ivrs.count), uint64_t(ivrs.understood));
    auto field = [](const uint8_t* bytes, unsigned count) {
        uint64_t value = 0;
        for (unsigned i = 0; i < count; ++i)
            value |= uint64_t(bytes[i]) << (8 * i);
        return value;
    };
    for (size_t i = 0; i < ivrs.count; ++i) {
        const auto& record = ivrs.records[i];
        const auto* bytes = ivrs.bytes + record.offset;
        if (record.type == 0x10 || record.type == 0x11 || record.type == 0x40) {
            KLOG(info, "survey", "IVHD type=%x offset=%x bytes=%u segment=%u unit=%x registers=%x",
                 uint64_t(record.type), uint64_t(record.offset), uint64_t(record.length),
                 field(bytes + 16, 2), field(bytes + 4, 2), field(bytes + 8, 8));
        } else if (record.type >= 0x20 && record.type <= 0x22) {
            KLOG(info, "survey",
                 "IVMD type=%x offset=%x first=%x auxiliary=%x base=%x length=%x flags=%x",
                 uint64_t(record.type), uint64_t(record.offset), field(bytes + 4, 2),
                 field(bytes + 6, 2), field(bytes + 16, 8), field(bytes + 24, 8),
                 uint64_t(bytes[1]));
        } else {
            KLOG(info, "survey", "unknown IVRS record type=%x offset=%x bytes=%u",
                 uint64_t(record.type), uint64_t(record.offset), uint64_t(record.length));
        }
    }

    // Resolve boot-critical endpoint scope from the published topology and
    // bounded PCI capability reads. This carries no ownership or DMA grant.
    const auto& inventory = pci::platform_inventory();
    pci::EcamTransport reader{fw.ecam, fw.ecam_count};
    const pci::Config config{&reader, pci::EcamTransport::read, 4096};
    constexpr const char* errors[]{"resolved",  "absent",   "unsupported",
                                   "ambiguous", "topology", "reserved"};
    static_assert(unsigned(ScopeError::reserved) + 1 == sizeof(errors) / sizeof(*errors));
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        // After PCI discovery, record every enabled bus master, including bridges
        // and devices with no ordinary IVRS requester entry. They matter to a
        // whole-engine handoff even when no Tunix driver will attach to them.
        uint32_t command;
        if (ivrs.length && !platform_dma_active() &&
            config.read(config.context, f.address, 4, 2, command) && (command & 4))
            KLOG(info, "handoff", "bus master %x:%x:%x.%x vendor=%x device=%x class=%x",
                 uint64_t(f.address.segment), uint64_t(f.address.bus), uint64_t(f.address.device),
                 uint64_t(f.address.function), uint64_t(f.vendor), uint64_t(f.device_id),
                 uint64_t(f.class_revision >> 8));
        const auto kind = f.class_revision >> 24;
        if (kind != 1 && kind != 2 && kind != 3 && (f.class_revision >> 16) != 0x0c03)
            continue;
        Scope scope{};
        const auto status = resolve(fw, inventory, config, i, scope);
        KLOG(info, "survey", "requester %x:%x:%x.%x scope=%s unit=%x registers=%x dma-source=%x",
             uint64_t(f.address.segment), uint64_t(f.address.bus), uint64_t(f.address.device),
             uint64_t(f.address.function), errors[unsigned(status)], uint64_t(scope.unit_id),
             scope.registers, uint64_t(scope.requester));
    }
    if (!reader.release())
        KLOG(warning, "survey", "ECAM survey mapping could not be retired");
}
#endif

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
