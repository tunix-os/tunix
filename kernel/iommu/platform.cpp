#include <kernel/iommu_platform.hpp>
#include <kernel/iommu_survey.hpp>
#include <kernel/n100_handoff.hpp>
#include <kernel/clock.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/ahci.hpp>
#include <kernel/iommu_q35.hpp>
#include <kernel/device_runtime.hpp>
#include <kernel/device_provider.hpp>
#include <kernel/nic_policy.hpp>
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

struct FaultIntake {
    Engine* engine;
    irq::Message message;
    thread::Completion event;
};

constinit FaultIntake intake[max_units]{};

void fault_irq(void* p) {
    auto& state = *static_cast<FaultIntake*>(p);
    state.engine->begin_fault_intake();
    state.engine->mask_fault_interrupt();
    state.event.signal();
}

void fault_worker(void* p) {
    auto& state = *static_cast<FaultIntake*>(p);
    for (;;) {
        state.event.wait();
        state.event.reset();
        Fault records[16];
        size_t count = 0;
        bool overflow = false;
        const bool valid = state.engine->faults(records, 16, count, &overflow);
        KLOG(error, "iommu", "normal runtime fault valid=%u count=%u overflow=%u",
             uint64_t(valid), uint64_t(count), uint64_t(overflow));
        bool owned = valid;
        for (size_t i = 0; i < count; ++i) {
            KLOG(error, "iommu", "fault requester=%x address=%x reason=%u write=%u",
                 uint64_t(records[i].requester), records[i].address,
                 uint64_t(records[i].reason), uint64_t(records[i].write));
            owned &= ahci::fault(*state.engine, records[i].requester);
        }
        if (!owned || (overflow && !ahci::owns_engine(*state.engine))) {
            ahci::contain();
            debug::panic("iommu", "unexpected platform traffic; protection and backing retained");
        }
        if (overflow) {
            ahci::contain(state.engine);
            state.engine->end_fault_intake();
            KLOG(error, "iommu", "kernel unit overflow; DMA retained, engine stays protected");
            return; // Lost fault ownership: keep unit fault source masked.
        }
        state.engine->end_fault_intake();
        if (!state.engine->unmask_fault_interrupt()) {
            ahci::contain();
            debug::panic("iommu", "fault rearm failed; backing retained");
        }
        if (state.engine->fault_pending())
            fault_irq(&state);
    }
}

void initialize(void*) {
    const auto& io = acpi::platform().io;
    transport = {io.ecam, io.ecam_count};
    const pci::Config config{&transport, pci::EcamTransport::read, 4096};
    const auto& inventory = pci::platform_inventory();
    // Admission above proves the bounded virtual platform. Claim complete
    // reviewed extents before quiescing/probing any candidate.
    if (!pci::acquire_boot_resources(inventory)) {
        return;
    }
    Q35Handoff handoff{config, &inventory, &io, &takeover, false};
    if (!takeover.prepare(io, pci::platform_discovery(), pci::platform_catalog(), config) ||
        !takeover.count() || takeover.count() > max_units) {
        return;
    }
    for (size_t i = 0; i < takeover.count(); ++i) {
        if (takeover.unit(i)->state != TakeoverState::planned) {
            return;
        }
    }
    // All requesters are accounted for before touching any engine. From this
    // point failures retain state and stop; there is no partial fallback.
    for (size_t i = 0; i < takeover.count(); ++i) {
        if (!takeover.quiesce(i, {&handoff, q35_handoff_platform, q35_handoff_function})) {
            return;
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
        if (!device::matches(device::nic::policy, f)) {
            continue;
        }
        Scope source;
        const auto* provider = device::reviewed_provider(f);
        if (bindings == 2 || !provider ||
            resolve(io, inventory, config, i, source) != ScopeError::none) {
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
        device_mmio[bindings] = memory::map_device({f.bars[0] & ~15ull}, provider->kernel_pages);
        if (!device_mmio[bindings].base) {
            return;
        }
        functions[bindings++] = &f;
    }
    if (TUNIX_AHCI_BOOT && !ahci::enroll(engines, count, takeover, config)) {
        return;
    }
    // AMD interrupt tables are provisioned for the boot-enrolled DMA domains.
    // Complete enrollment before making any remapped IRQ source visible.
    if (!initialize_interrupts(engines, count, takeover)) {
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
            !thread::create(fault_worker, &state, {0}) ||
            !engines[i].configure_fault_interrupt(state.message.vector,
                                                  x86::current_cpu().apic_id.value)) {
            return;
        }
        if (engines[i].fault_pending()) {
            fault_irq(&state);
        }
    }
    if (TUNIX_AHCI_BOOT && !ahci::start()) {
        ahci::contain();
        return;
    }
    if (TUNIX_AHCI_TEST) {
        ahci::test();
    }
    success = transport.release();
    if (success) {
        KLOG(info, "iommu",
             "normal runtime ready units=%u DMA=default-deny IRQ=remapped grants=0 bindings=%u",
             uint64_t(count), uint64_t(bindings));
    }
}
}

#if TUNIX_DIAGNOSTIC_BOOT
namespace {
// Firmware identifies this page as a DRHD register aperture. Reject aliases of
// known interrupt/timer/ECAM/display apertures before even a read-only mapping.
void report_intel_registers(uint64_t base) {
    const auto& platform = acpi::platform();
    const auto& boot = memory::boot_information();
    if (!base || (base & 4095) || base > UINT64_MAX - 4096)
        return;
    auto overlaps = [&](uint64_t first, uint64_t bytes) {
        return bytes && first <= UINT64_MAX - bytes && base < first + bytes && first < base + 4096;
    };
    bool conflict = overlaps(platform.local_apic_address, 4096) ||
                    overlaps(boot.framebuffer().address, boot.framebuffer().bytes);
    for (size_t i = 0; i < platform.io_apic_count; ++i)
        conflict |= overlaps(platform.io_apics[i].address, 4096);
    for (size_t i = 0; i < platform.hpet_count; ++i)
        conflict |= platform.hpets[i].registers.space == 0 && overlaps(platform.hpets[i].registers.address, 4096);
    for (size_t i = 0; i < platform.io.ecam_count; ++i) {
        const auto& e = platform.io.ecam[i];
        conflict |= overlaps(e.base + (uint64_t(e.first_bus) << 20),
                             (uint64_t(e.last_bus) - e.first_bus + 1) << 20);
    }
    if (conflict || !device::reserve_ownership({device::SpaceKind::memory, 0}, {base, base + 4096}, 0)) {
        KLOG(warning, "iommu-survey", "VT-d aperture refused at %x", base);
        return;
    }
    const auto mapping = memory::map_device({base}, 1, memory::Access::read_only);
    if (!mapping.base) {
        KLOG(warning, "iommu-survey", "VT-d read-only map refused at %x", base);
        return;
    }
    memory::Mapping check;
    if (!memory::query({reinterpret_cast<uintptr_t>(mapping.base)}, check) ||
        check.access != memory::Access::read_only || check.cache != memory::Cache::uncached)
        debug::panic("iommu-survey", "register mapping protection mismatch");
    const RegisterReader reader{mapping.base, [](void* context, unsigned offset, unsigned width, uint64_t& value) {
        if ((width != 4 && width != 8) || offset > 4096 - width || (offset & (width - 1)))
            return false;
        const auto address = reinterpret_cast<uintptr_t>(context) + offset;
        value = width == 4 ? *reinterpret_cast<volatile uint32_t*>(address) :
                             *reinterpret_cast<volatile uint64_t*>(address);
        return true;
    }};
    IntelSnapshot snapshot;
    const bool valid = survey_intel(reader, snapshot);
    if (!memory::unmap_device(mapping))
        debug::panic("iommu-survey", "register alias retirement failed");
    if (!valid) {
        KLOG(warning, "iommu-survey", "VT-d snapshot inaccessible or unstable at %x", base);
        return;
    }
    KLOG(info, "iommu-survey", "VT-d base=%x VER=%x CAP=%x ECAP=%x", base,
         uint64_t(snapshot.version), snapshot.capability, snapshot.extended);
    KLOG(info, "iommu-survey", "VT-d GSTS=%x RTADDR=%x FSTS=%x", uint64_t(snapshot.status),
         snapshot.root, uint64_t(snapshot.fault_status));
    KLOG(info, "iommu-survey", "VT-d IQA=%x IRTA=%x firmware-active=%u", snapshot.queue,
         snapshot.interrupts, uint64_t(snapshot.firmware_active()));
}

// Reviewed N100 layout only. Retain firmware ownership; borrow an RO/UC alias
// of the GGTT window, never the adjacent command/engine register block.
void report_graphics_translations(const GraphicsSnapshot& gpu, const GraphicsHostSnapshot& host,
                                  ReservedMemory reservation) {
    const auto& boot = memory::boot_information();
    if (!n100_graphics_reserved_layout(gpu, host, reservation.begin, reservation.end) ||
        !boot.reserved_dma_memory({reservation.begin, reservation.end}) ||
        ((gpu.control >> 6) & 3) != 3 || !(gpu.command & 2) || (gpu.bars[0] & 15) != 4 || (gpu.bars[2] & 15) != 12) {
        KLOG(warning, "iommu-survey", "graphics GGTT skipped: layout/ownership prerequisites absent");
        return;
    }
    const uint64_t registers = (uint64_t(gpu.bars[1]) << 32) | (gpu.bars[0] & ~15u);
    const uint64_t aperture = (uint64_t(gpu.bars[3]) << 32) | (gpu.bars[2] & ~15u);
    constexpr uint64_t register_bytes = 16u << 20, table_bytes = 8u << 20;
    const auto& frame = boot.framebuffer();
    if (!registers || (registers & (register_bytes - 1)) ||
        registers > UINT64_MAX - register_bytes || !aperture || !frame.bytes ||
        frame.address < aperture || frame.address - aperture > UINT64_MAX - frame.bytes ||
        boot.overlaps_framebuffer({registers, registers + register_bytes}))
        return;
    const auto table = registers + table_bytes;
    if (!device::reserve_ownership({device::SpaceKind::memory, 0},
                                   {registers, registers + register_bytes}, 0))
        return;
    const auto mapping = memory::map_device({table}, table_bytes / 4096, memory::Access::read_only);
    if (!mapping.base) {
        KLOG(warning, "iommu-survey", "graphics GGTT read-only mapping refused");
        return;
    }
    struct Context { uintptr_t base; uint64_t deadline; } context{
        reinterpret_cast<uintptr_t>(mapping.base), clock::now() + 10000000000ull};
    const RegisterReader reader{&context, [](void* opaque, unsigned offset, unsigned width, uint64_t& value) {
        const auto& c = *static_cast<Context*>(opaque);
        if (width != 8 || (offset & 7) || offset >= (8u << 20) ||
            (!(offset & 4095) && clock::now() >= c.deadline))
            return false;
        value = *reinterpret_cast<volatile uint64_t*>(c.base + offset);
        return true;
    }};
    KLOG(info, "iommu-survey", "graphics layout agrees; surveying GGTT read-only (10s bound)");
    GraphicsTranslationSnapshot result;
    const bool valid = survey_n100_graphics_translations(reader, table_bytes, reservation.begin,
        reservation.end, frame.address - aperture, frame.bytes, result);
    if (!memory::unmap_device(mapping))
        debug::panic("iommu-survey", "graphics alias retirement failed");
    if (!valid) {
        KLOG(warning, "iommu-survey", "graphics GGTT incomplete/unstable; no preservation proof");
        return;
    }
    KLOG(info, "iommu-survey", "graphics GGTT present=%u outside=%u unsupported=%u framebuffer-missing=%u",
         result.present, result.outside, result.unsupported, result.framebuffer_missing);
    if (result.outside)
        KLOG(warning, "iommu-survey", "graphics GGTT first outside index=%x entry=%x",
             result.first_outside_index, result.first_outside_entry);
    KLOG(info, "iommu-survey", "graphics GGTT observation grants no ownership or DMA authority");
}

// Survey validated firmware, PCI state and read-only DRHD/qualified GGTT views.
// No BAR sizing, BME changes, graphics writes or hardware takeover.
void report_handoff_obligations(const acpi::IoFirmware& io) {
    const auto value = [](const uint8_t* p, unsigned bytes) {
        uint64_t result = 0;
        for (unsigned i = 0; i < bytes; ++i)
            result |= uint64_t(p[i]) << (8 * i);
        return result;
    };
    KLOG(info, "iommu-survey", "read-only firmware/PCI evidence; no hardware handoff");
    for (size_t i = 0; i < io.dmar.count; ++i) {
        const auto& record = io.dmar.records[i];
        const auto* p = io.dmar.bytes + record.offset;
        if (record.type == 0) {
            KLOG(info, "iommu-survey", "DRHD segment=%u registers=%x flags=%x size-code=%u",
                 value(p + 6, 2), value(p + 8, 8), uint64_t(p[4]), uint64_t(p[5]));
            report_intel_registers(value(p + 8, 8));
        } else if (record.type == 1) {
            KLOG(info, "iommu-survey", "RMRR segment=%u base=%x inclusive-end=%x",
                 value(p + 6, 2), value(p + 8, 8), value(p + 16, 8));
        } else {
            KLOG(info, "iommu-survey", "DMAR record type=%u bytes=%u",
                 uint64_t(record.type), uint64_t(record.length));
        }
    }
    const auto& discovery = pci::platform_discovery();
    if (discovery.state != pci::DiscoveryState::complete) {
        KLOG(warning, "iommu-survey", "routing skipped: incomplete PCI discovery");
        return;
    }
    pci::EcamTransport ecam{io.ecam, io.ecam_count};
    const pci::Config config{&ecam, pci::EcamTransport::read, 4096};
    const auto& inventory = discovery.inventory;
    GraphicsSnapshot saved_gpu;
    GraphicsHostSnapshot saved_host;
    ReservedMemory saved_reservation{};
    unsigned gpu_count = 0, host_count = 0, reservation_count = 0;
    uint16_t gpu_segment = 0, host_segment = 0;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& function = inventory.functions[i];
        device::survey_n100_controller(function, config);
        if (function.vendor == 0x8086 && (function.device_id == 0x46d1 || function.device_id == 0x461c)) {
            struct Context { pci::Config config; pci::Address address; } context{config, function.address};
            GraphicsSnapshot graphics;
            const RegisterReader reader{&context, [](void* opaque, unsigned offset, unsigned width, uint64_t& value) {
                auto& c = *static_cast<Context*>(opaque);
                uint32_t raw;
                if (!c.config.read(c.config.context, c.address, offset, width, raw))
                    return false;
                value = raw;
                return true;
            }};
            GraphicsHostSnapshot host;
            if (function.device_id == 0x461c) {
                if (survey_n100_graphics_host(reader, host)) {
                    ++host_count;
                    saved_host = host;
                    host_segment = function.address.segment;
                    KLOG(info, "iommu-survey", "graphics host GGC=%x BDSM=%x BGSM=%x",
                         uint64_t(host.control), uint64_t(host.data), uint64_t(host.gtt));
                    KLOG(info, "iommu-survey", "graphics host TSEGMB=%x TOLUD=%x (raw evidence)",
                         uint64_t(host.tseg), uint64_t(host.low_top));
                } else {
                    KLOG(warning, "iommu-survey", "graphics host configuration unavailable or unstable");
                }
            } else if (survey_n100_graphics(reader, graphics)) {
                ++gpu_count;
                saved_gpu = graphics;
                gpu_segment = function.address.segment;
                KLOG(info, "iommu-survey", "graphics command=%x GGC=%x BDSM=%x:%x",
                     uint64_t(graphics.command), uint64_t(graphics.control),
                     uint64_t(graphics.base_high), uint64_t(graphics.base_low));
                KLOG(info, "iommu-survey", "graphics BAR0=%x:%x BAR2=%x:%x (no sizing)",
                     uint64_t(graphics.bars[1]), uint64_t(graphics.bars[0]),
                     uint64_t(graphics.bars[3]), uint64_t(graphics.bars[2]));
                KLOG(info, "iommu-survey", "graphics DSM=[%x,%x) reserved-map=%u (no authority)",
                     graphics.data_begin, graphics.data_end,
                     uint64_t(memory::boot_information().reserved_dma_memory({graphics.data_begin, graphics.data_end})));
            } else {
                KLOG(warning, "iommu-survey", "graphics configuration absent, unsupported or unstable");
            }
        }
        Scope scope{};
        const auto result = resolve(io, inventory, config, i, scope);
        const char* reason = "unknown";
        switch (result) {
        case ScopeError::none: reason = "resolved"; break;
        case ScopeError::absent: reason = "absent"; break;
        case ScopeError::unsupported: reason = "unsupported"; break;
        case ScopeError::ambiguous: reason = "ambiguous"; break;
        case ScopeError::topology: reason = "topology"; break;
        case ScopeError::reserved: reason = "reserved-memory"; break;
        }
        if (io.dmar.length) {
            ReservedMemory reservations[acpi::IoTable::max_records];
            size_t obligations = 0;
            Scope observed;
            const auto inspected = inspect_intel_route(io, inventory, config, i, observed,
                                                       reservations, acpi::IoTable::max_records, obligations);
            if (inspected == ScopeError::none) {
                if (function.vendor == 0x8086 && function.device_id == 0x46d1 && obligations == 1) {
                    ++reservation_count;
                    saved_reservation = reservations[0];
                }
                KLOG(info, "iommu-survey", "observed unit=%x requester=%x reserved-ranges=%u (no authority)",
                     observed.registers, uint64_t(observed.requester), uint64_t(obligations));
                for (size_t n = 0; n < obligations; ++n) {
                    const auto& extent = reservations[n];
                    KLOG(info, "iommu-survey", "required reserved extent [%x,%x)",
                         extent.begin, extent.end);
                    KLOG(info, "iommu-survey", "reserved boot-map coverage=%u (not graphics ownership)",
                         uint64_t(memory::boot_information().reserved_dma_memory({extent.begin, extent.end})));
                }
            } else {
                KLOG(warning, "iommu-survey", "observational routing refused error=%u", uint64_t(inspected));
            }
        }
        const auto a = function.address;
        KLOG(info, "iommu-survey", "%u:%u:%u.%u BME=%u route=%s unit=%x",
             uint64_t(a.segment), uint64_t(a.bus), uint64_t(a.device), uint64_t(a.function),
             uint64_t((function.command >> 2) & 1), reason,
             result == ScopeError::none ? scope.registers : 0ull);
    }
    if (gpu_count == 1 && host_count == 1 && reservation_count == 1 && gpu_segment == host_segment)
        report_graphics_translations(saved_gpu, saved_host, saved_reservation);
    KLOG(info, "iommu-survey", "BME snapshot is not DMA drain, IRQ quiescence or firmware release");
}
}
#endif

bool initialize_platform() {
    const auto& io = acpi::platform().io;
    if (!io.dmar.length && !io.ivrs.length) {
        return true; // No unit advertised; ordinary boot needs no DMA authority.
    }
#if TUNIX_DIAGNOSTIC_BOOT
    report_handoff_obligations(io);
#endif
    // Probe this emulator-specific port only under the reviewed KVM profile.
    // Hypervisor discovery is read-only and does not touch physical I/O ports.
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    bool kvm = c & (1u << 31);
    if (kvm) {
        asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x40000000), "c"(0));
        // QEMU's default KVM CPUID signature, in EBX/ECX/EDX order.
        kvm = b == 0x4b4d564b && c == 0x564b4d56 && d == 0x4d;
    }
    if (!kvm) {
        KLOG(warning, "iommu", "activation refused: no reviewed KVM platform; physical handoff unqualified");
        return true;
    }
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
    if (!TUNIX_ACPI_HARDWARE || pci::platform_discovery().state != pci::DiscoveryState::complete ||
        !pci::platform_resources().ready() || io.ecam_count != 1 ||
        !q35_supported(pci::platform_inventory(), false)) {
        KLOG(warning, "iommu", "activation refused: incomplete or unsupported platform ownership");
        return true;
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
