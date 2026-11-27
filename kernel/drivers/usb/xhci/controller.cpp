#include "internal.hpp"
#include <kernel/usb/xhci_ring.hpp>
#include <kernel/usb/xhci_start.hpp>
#include <kernel/usb/xhci_protocol.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>
#include <kernel/pci_transport.hpp>

namespace kernel::usb::xhci {
namespace detail {
constinit Controller controllers[max_controllers];
unsigned count;

uint32_t read(Controller& c, unsigned at) {
    return *reinterpret_cast<volatile uint32_t*>(uintptr_t(c.mmio.base) + at);
}

void write(Controller& c, unsigned at, uint32_t value) {
    *reinterpret_cast<volatile uint32_t*>(uintptr_t(c.mmio.base) + at) = value;
}

void interrupt(void* context) {
    auto& c = *static_cast<Controller*>(context);
    // Complete/flush source acknowledgement before publishing to a worker on
    // another CPU. It can advance ERDP immediately; waking first could clear a
    // newer pending event with this IRQ's late W1C write.
    write(c, c.capability.operation + 4, 1u << 3);
    write(c, c.capability.runtime + 0x20, 3);
    (void)read(c, c.capability.runtime + 0x20);
    __atomic_add_fetch(&c.interrupts, uint64_t(1), __ATOMIC_RELEASE);
    c.wake.wake_one(); // Ring consumption remains the sole worker's job.
}

device::ControllerControl io(Controller& c) {
    return {{&c, uint32_t(c.pages * 4096),
             [](void* p, uint32_t at, uint32_t& value) {
                 value = read(*static_cast<Controller*>(p), at);
                 return true;
             }},
            [](void* p, uint32_t at, uint32_t value) {
                write(*static_cast<Controller*>(p), at, value);
                return true;
            },
            [](void*) { return clock::now(); },
            [](void*) { thread::sleep_until(clock::now() + 100000); }};
}

bool finish(iommu::Engine& e, iommu::Engine::Completion& token, bool okay) {
    e.submission_mutex().unlock();
    return okay && e.wait(token);
}
}

using namespace detail;

bool retain(size_t index, uint64_t bar, size_t bytes) {
    if (count == max_controllers || index >= pci::platform_inventory().count || !bar ||
        bytes < 4096 || bytes > UINT32_MAX || (bytes & (bytes - 1)) ||
        (bar & (bytes - 1)) || bar > UINT64_MAX - bytes)
        return false;
    for (unsigned i = 0; i < count; ++i)
        if (controllers[i].index == index || controllers[i].physical == bar)
            return false;
    auto& c = controllers[count++];
    c.index = index;
    c.physical = bar;
    c.pages = bytes / 4096;
    return true;
}

bool enroll(iommu::Engine* engines, size_t n, const iommu::TakeoverPlan& plan, pci::Config config,
            bool physical) {
    for (unsigned i = 0; i < count; ++i) {
        auto& c = controllers[i];
        const auto& inv = pci::platform_inventory();
        const auto& f = inv.functions[c.index];
        if (c.engine || (f.class_revision >> 8) != 0x0c0330 || !f.capabilities[pci::msi] ||
            f.ambiguous_capabilities)
            return false;
        // The strict virtual resolver rejects any RMRR anywhere in DMAR. This
        // physical adapter instead consumes the completed board handoff, then
        // separately requires that this controller has NO reserved DMA ranges.
        // The graphics reservation never becomes a USB identity mapping.
        iommu::ReservedMemory reserved[8];
        size_t reserved_count = 0;
        const auto route =
            physical && acpi::platform().io.dmar.length ? iommu::inspect_intel_route(acpi::platform().io, inv, config, c.index,
                                                  c.source, reserved, 8, reserved_count)
                     : iommu::resolve(acpi::platform().io, inv, config, c.index, c.source);
        if (route != iommu::ScopeError::none || reserved_count) {
            KLOG(error, "xhci", "route refused controller=%u error=%u reservations=%u", uint64_t(i),
                 uint64_t(route), uint64_t(reserved_count));
            return false;
        }
        for (size_t u = 0; u < n; ++u) {
            const auto& s = plan.unit(u)->scope;
            if (s.registers == c.source.registers && s.segment == c.source.segment &&
                s.vendor == c.source.vendor && plan.covers(u, c.source.requester)) {
                if (c.engine)
                    return false;
                c.engine = &engines[u];
            }
        }
        if (!c.engine || !c.engine->attach(c.domain, c.source) || !c.engine->block(c.domain)) {
            KLOG(error, "xhci", "domain enrollment refused controller=%u requester=%x", uint64_t(i),
                 uint64_t(c.source.requester));
            return false;
        }
        const auto& fw = acpi::platform().io;
        const auto* ecam =
            pci::ecam_for_bus(fw.ecam, fw.ecam_count, f.address.segment, f.address.bus);
        uint64_t physical;
        if (!ecam || !pci::ecam_address(*ecam, f.address, 0, 4, physical))
            return false;
        c.config = memory::map_device({physical}, 1);
        c.mmio = memory::map_device({c.physical}, c.pages);
        if (!c.config.base || !c.mmio.base || !inspect(io(c).registers, c.capability) ||
            c.capability.scratchpads > max_scratchpads ||
            !xhci::protocols(io(c).registers, c.capability, c.protocols)) {
            KLOG(error, "xhci", "capability admission refused controller=%u BAR=%x", uint64_t(i),
                 c.physical);
            return false;
        }
        KLOG(info, "xhci", "enrolled controller=%u requester=%x ports=%u scratchpads=%u",
             uint64_t(i), uint64_t(c.source.requester), uint64_t(c.capability.ports),
             uint64_t(c.capability.scratchpads));
    }
    return true;
}

bool startup_test() {
    for (unsigned i = 0; i < count; ++i) {
        auto& c = controllers[i];
        c.ordinal = i;
        c.persistent = TUNIX_USB_BOOT;
        auto& e = *c.engine;
        const auto& f = pci::platform_inventory().functions[c.index];
        auto* config = static_cast<volatile uint8_t*>(c.config.base);
        auto* command = reinterpret_cast<volatile uint16_t*>(config + 4);
        auto* msi = reinterpret_cast<volatile uint16_t*>(config + f.capabilities[pci::msi] + 2);
        // The handoff provider must retire firmware MSI-X before we select MSI.
        if (f.capabilities[pci::msix] &&
            (*reinterpret_cast<volatile uint16_t*>(config + f.capabilities[pci::msix] + 2) & 0x8000))
            return false;
        if ((*command & 4) || (*msi & 1) || !(*msi & 128))
            return false;
        c.device_page = 5 + c.capability.scratchpads;
        unsigned pages = c.device_page + max_slots * device_pages;
        if (c.persistent) {
            // The xHCI Normal TRB buffer cannot cross a 64 KiB boundary.
            c.storage_page = ((pages + 16) & ~15u) - 1;
            pages = c.storage_page + storage::BulkOnly::payload_bytes / 4096;
        }
        c.dma = memory::allocate_pages(pages);
        if (!c.dma.base)
            return false;
        iommu::Engine::Completion prepared;
        if (!e.submission_mutex().lock())
            return false;
        if (!finish(e, prepared, e.prepare(c.domain, &prepared)))
            return false;
        for (unsigned page = 0; page < pages; ++page) {
            memory::Mapping m;
            if (!memory::query({uintptr_t(c.dma.base) + page * 4096}, m))
                return false;
            iommu::Engine::Completion mapped;
            if (!e.submission_mutex().lock())
                return false;
            if (!finish(e, mapped,
                        e.map(c.domain, 0x1000 + page * 4096, m.physical.value & ~4095ull, true,
                              true, &mapped)))
                return false;
        }
        auto* bytes = static_cast<uint8_t*>(c.dma.base);
        if (!c.commands.initialize(reinterpret_cast<Trb*>(bytes + 4096), 0x2000, 256) ||
            !c.events.initialize(reinterpret_cast<Trb*>(bytes + 8192), 0x3000, 256))
            return false;
        auto* dcbaa = reinterpret_cast<uint64_t*>(bytes);
        auto* erst = reinterpret_cast<uint64_t*>(bytes + 12288);
        erst[0] = 0x3000;
        erst[1] = 256;
        if (c.capability.scratchpads) {
            dcbaa[0] = 0x5000;
            auto* scratch = reinterpret_cast<uint64_t*>(bytes + 16384);
            for (unsigned p = 0; p < c.capability.scratchpads; ++p)
                scratch[p] = 0x6000 + p * 4096;
        }
        if (!irq::create_message(c.message, interrupt, &c))
            return false;
        // This explicit native diagnostic has no userspace grants. Reserve the
        // final two message slots for its boot-long kernel-owned controllers.
        const unsigned message_slot = 62 + i;
        iommu::Engine::Completion routed;
        if (!e.submission_mutex().lock())
            return false;
        if (!finish(e, routed,
                    e.interrupt(message_slot, c.source, x86::current_cpu().apic_id.value,
                                c.message.vector, &routed)))
            return false;
        auto* address = reinterpret_cast<volatile uint32_t*>(config + f.capabilities[pci::msi] + 4);
        auto* data = reinterpret_cast<volatile uint16_t*>(config + f.capabilities[pci::msi] + 12);
        address[0] = e.message_address(message_slot);
        address[1] = 0;
        *data = e.message_data(message_slot);
        asm volatile("sfence" ::: "memory");
        if (!start(io(c), c.capability,
                   {0x1000, 0x2000, 0x3000, 0x4000, 256,
                    uint8_t(c.capability.slots < 8 ? c.capability.slots : 8)},
                   c.transition, {&c, [](void* p) {
                                      auto& c = *static_cast<Controller*>(p);
                                      const auto& f = pci::platform_inventory().functions[c.index];
                                      auto* config = static_cast<volatile uint8_t*>(c.config.base);
                                      auto* command =
                                          reinterpret_cast<volatile uint16_t*>(config + 4);
                                      auto* msi = reinterpret_cast<volatile uint16_t*>(
                                          config + f.capabilities[pci::msi] + 2);
                                      *msi = (*msi & ~0x71u) | 1u;
                                      *command = *command | 6u | 0x400u;
                                      return (*command & 0x406) == 0x406 && (*msi & 1);
                                  }})) {
            KLOG(error, "xhci", "start failed controller=%u offset=%x error=%u status=%x",
                 uint64_t(i), uint64_t(c.transition.failed_offset),
                 uint64_t(c.transition.transition.error),
                 uint64_t(c.transition.transition.last_status));
            return false;
        }
        for (unsigned port = 0; port < c.capability.ports; ++port) {
            const auto status = read(c, c.capability.operation + 0x400 + port * 16);
            KLOG(info, "xhci", "controller=%u port=%u USB=%u status=%x", uint64_t(i),
                 uint64_t(port + 1), uint64_t(c.protocols.ports[port].major), uint64_t(status));
        }
        uint64_t ticket;
        if (!c.commands.submit({0, 0, 23u << 10}, ticket))
            return false;
        asm volatile("sfence" ::: "memory");
        write(c, c.capability.doorbells, 0);
        const auto deadline = clock::now() + 1000000000ull;
        bool completed = false;
        do {
            Trb event;
            for (unsigned budget = 0; budget < 256 && c.events.pop(event); ++budget) {
                const unsigned type = (event.control >> 10) & 63;
                if (type == 33) {
                    if (completed || event.parameter != ticket || (event.status >> 24) != 1 ||
                        !c.commands.complete(event.parameter))
                        return false;
                    completed = true;
                } else if (type != 34)
                    return false;
            }
            const auto erdp = c.events.dequeue();
            write(c, c.capability.runtime + 0x38, uint32_t(erdp) | 8);
            write(c, c.capability.runtime + 0x3c, uint32_t(erdp >> 32));
            if (completed && __atomic_load_n(&c.interrupts, __ATOMIC_ACQUIRE))
                break;
            thread::sleep_until(clock::now() + 100000);
        } while (clock::now() < deadline);
        if (!completed || !__atomic_load_n(&c.interrupts, __ATOMIC_ACQUIRE))
            return false;
        KLOG(info, "xhci", "controller=%u command completion and remapped IRQ passed ports=%u",
             uint64_t(i), uint64_t(c.capability.ports));
        if (!inventory::controller(c.ordinal, false) || !enumerate(c) ||
            !inventory::controller(c.ordinal, true))
            return false;
        if (c.persistent) {
            if (!thread::create(worker, &c))
                return false;
            continue;
        }
        // This diagnostic stops after enumeration. Retain all backing and
        // mappings; every probed slot has completed Disable Slot before this halt.
        write(c, c.capability.operation, 0);
        const auto stop_deadline = clock::now() + 1000000000ull;
        while (!(read(c, c.capability.operation + 4) & 1)) {
            if (clock::now() >= stop_deadline)
                return false;
            thread::sleep_until(clock::now() + 100000);
        }
        *msi = *msi & ~1u;
        *command = *command & ~4u;
        if ((*msi & 1) || (*command & 4))
            return false;
    }
    return true;
}
}
