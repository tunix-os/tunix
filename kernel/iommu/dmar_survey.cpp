#include <kernel/dmar_handoff.hpp>
#include <kernel/drivers/intel_stolen.hpp>
#include <kernel/iommu_scope.hpp>
#include <kernel/acpi.hpp>
#include <kernel/pci_transport.hpp>
#include <kernel/device_ownership.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>

#if TUNIX_DIAGNOSTIC_BOOT
namespace kernel::iommu::dmar {
using namespace device::intel_gop;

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
        conflict |= platform.hpets[i].registers.space == 0 &&
                    overlaps(platform.hpets[i].registers.address, 4096);
    for (size_t i = 0; i < platform.io.ecam_count; ++i) {
        const auto& e = platform.io.ecam[i];
        conflict |= overlaps(e.base + (uint64_t(e.first_bus) << 20),
                             (uint64_t(e.last_bus) - e.first_bus + 1) << 20);
    }
    if (conflict ||
        !device::reserve_ownership({device::SpaceKind::memory, 0}, {base, base + 4096}, 0)) {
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
    const RegisterReader reader{
        mapping.base, [](void* context, unsigned offset, unsigned width, uint64_t& value) {
            if ((width != 4 && width != 8) || offset > 4096 - width || (offset & (width - 1)))
                return false;
            const auto address = reinterpret_cast<uintptr_t>(context) + offset;
            value = width == 4 ? *reinterpret_cast<volatile uint32_t*>(address)
                               : *reinterpret_cast<volatile uint64_t*>(address);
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
        ((gpu.control >> 6) & 3) != 3 || !(gpu.command & 2) || (gpu.bars[0] & 15) != 4 ||
        (gpu.bars[2] & 15) != 12) {
        KLOG(warning, "iommu-survey",
             "graphics GGTT skipped: layout/ownership prerequisites absent");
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

    struct Context {
        uintptr_t base;
        uint64_t deadline;
    } context{reinterpret_cast<uintptr_t>(mapping.base), clock::now() + 10000000000ull};

    const RegisterReader reader{&context,
                                [](void* opaque, unsigned offset, unsigned width, uint64_t& value) {
                                    const auto& c = *static_cast<Context*>(opaque);
                                    if (width != 8 || (offset & 7) || offset >= (8u << 20) ||
                                        (!(offset & 4095) && clock::now() >= c.deadline))
                                        return false;
                                    value = *reinterpret_cast<volatile uint64_t*>(c.base + offset);
                                    return true;
                                }};
    KLOG(info, "iommu-survey", "graphics layout agrees; surveying GGTT read-only (10s bound)");
    GraphicsTranslationSnapshot result;
    const bool valid =
        survey_n100_graphics_translations(reader, table_bytes, reservation.begin, reservation.end,
                                          frame.address - aperture, frame.bytes, result);
    if (!memory::unmap_device(mapping))
        debug::panic("iommu-survey", "graphics alias retirement failed");
    if (!valid) {
        KLOG(warning, "iommu-survey", "graphics GGTT incomplete/unstable; no preservation proof");
        return;
    }
    KLOG(info, "iommu-survey",
         "graphics GGTT present=%u outside=%u unsupported=%u framebuffer-missing=%u",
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
            KLOG(info, "iommu-survey", "RMRR segment=%u base=%x inclusive-end=%x", value(p + 6, 2),
                 value(p + 8, 8), value(p + 16, 8));
        } else {
            KLOG(info, "iommu-survey", "DMAR record type=%u bytes=%u", uint64_t(record.type),
                 uint64_t(record.length));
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
        device::survey_controller_configuration(function, config);
        if (matches_gpu(function) || matches_host(function)) {
            struct Context {
                pci::Config config;
                pci::Address address;
            } context{config, function.address};

            GraphicsSnapshot graphics;
            const RegisterReader reader{
                &context, [](void* opaque, unsigned offset, unsigned width, uint64_t& value) {
                    auto& c = *static_cast<Context*>(opaque);
                    uint32_t raw;
                    if (!c.config.read(c.config.context, c.address, offset, width, raw))
                        return false;
                    value = raw;
                    return true;
                }};
            GraphicsHostSnapshot host;
            if (matches_host(function)) {
                if (survey_n100_graphics_host(reader, host)) {
                    ++host_count;
                    saved_host = host;
                    host_segment = function.address.segment;
                    KLOG(info, "iommu-survey", "graphics host GGC=%x BDSM=%x BGSM=%x",
                         uint64_t(host.control), uint64_t(host.data), uint64_t(host.gtt));
                    KLOG(info, "iommu-survey", "graphics host TSEGMB=%x TOLUD=%x (raw evidence)",
                         uint64_t(host.tseg), uint64_t(host.low_top));
                } else {
                    KLOG(warning, "iommu-survey",
                         "graphics host configuration unavailable or unstable");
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
                     uint64_t(memory::boot_information().reserved_dma_memory(
                         {graphics.data_begin, graphics.data_end})));
            } else {
                KLOG(warning, "iommu-survey",
                     "graphics configuration absent, unsupported or unstable");
            }
        }
        Scope scope{};
        const auto result = resolve(io, inventory, config, i, scope);
        const char* reason = "unknown";
        switch (result) {
        case ScopeError::none:
            reason = "resolved";
            break;
        case ScopeError::absent:
            reason = "absent";
            break;
        case ScopeError::unsupported:
            reason = "unsupported";
            break;
        case ScopeError::ambiguous:
            reason = "ambiguous";
            break;
        case ScopeError::topology:
            reason = "topology";
            break;
        case ScopeError::reserved:
            reason = "reserved-memory";
            break;
        }
        if (io.dmar.length) {
            auto* reservations = static_cast<ReservedMemory*>(
                memory::allocate_zeroed(io.dmar.count, sizeof(ReservedMemory)));
            if (io.dmar.count && !reservations) {
                KLOG(warning, "iommu-survey", "cannot allocate reservation report");
                return;
            }
            size_t obligations = 0;
            Scope observed;
            const auto inspected =
                inspect_intel_route(io, inventory, config, i, observed, reservations,
                                    io.dmar.count, obligations);
            if (inspected == ScopeError::none) {
                if (matches_gpu(function) && obligations == 1) {
                    ++reservation_count;
                    saved_reservation = reservations[0];
                }
                KLOG(info, "iommu-survey",
                     "observed unit=%x requester=%x reserved-ranges=%u (no authority)",
                     observed.registers, uint64_t(observed.requester), uint64_t(obligations));
                for (size_t n = 0; n < obligations; ++n) {
                    const auto& extent = reservations[n];
                    KLOG(info, "iommu-survey", "required reserved extent [%x,%x)", extent.begin,
                         extent.end);
                    KLOG(info, "iommu-survey",
                         "reserved boot-map coverage=%u (not graphics ownership)",
                         uint64_t(memory::boot_information().reserved_dma_memory(
                             {extent.begin, extent.end})));
                }
            } else {
                KLOG(warning, "iommu-survey", "observational routing refused error=%u",
                     uint64_t(inspected));
            }
            memory::deallocate(reservations);
        }
        const auto a = function.address;
        KLOG(info, "iommu-survey", "%u:%u:%u.%u BME=%u route=%s unit=%x", uint64_t(a.segment),
             uint64_t(a.bus), uint64_t(a.device), uint64_t(a.function),
             uint64_t((function.command >> 2) & 1), reason,
             result == ScopeError::none ? scope.registers : 0ull);
    }
    if (gpu_count == 1 && host_count == 1 && reservation_count == 1 && gpu_segment == host_segment)
        report_graphics_translations(saved_gpu, saved_host, saved_reservation);
    KLOG(info, "iommu-survey", "BME snapshot is not DMA drain, IRQ quiescence or firmware release");
}
}
#endif
