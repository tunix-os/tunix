// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include <kernel/usb/xhci_ring.hpp>
#include <kernel/usb/xhci_start.hpp>
#include <kernel/usb/xhci_protocol.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/heap.hpp>
#include <new>
#include <kernel/debug.hpp>
#include <kernel/pci_transport.hpp>

namespace kernel::usb::xhci {
namespace detail {
constexpr unsigned default_event_segments = 2; // Linux's primary interrupter default.
constexpr unsigned dcbaa_page = 0, command_page = 1, event_page = 2;
constexpr unsigned page_trbs = memory::page_size / sizeof(Trb);

unsigned event_segments(const Capability& capability) {
    return capability.event_segments < default_event_segments ? capability.event_segments
                                                              : default_event_segments;
}

Controller* controllers;
Controller** tail = &controllers;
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

bool allocate_dma(Controller& c, memory::PageAllocation& backing, unsigned first, unsigned pages) {
    auto& e = *c.engine;
    backing = memory::allocate_pages(pages);
    if (!backing.base)
        return false;
    for (unsigned page = 0; page < pages; ++page) {
        memory::Mapping m;
        if (!memory::query({uintptr_t(backing.base) + page * 4096}, m))
            return false;
        iommu::Engine::Completion mapped;
        if (!e.submission_mutex().lock())
            return false;
        if (!finish(e, mapped,
                    e.map(c.domain, iova(first + page), m.physical.value & ~4095ull, true, true,
                          &mapped)))
            return false;
    }
    return true;
}

bool unmap_dma(Controller& c, unsigned first, unsigned pages) {
    auto& e = *c.engine;
    for (unsigned i = 0; i < pages; ++i) {
        iommu::Engine::Completion removed;
        if (!e.submission_mutex().lock() ||
            !finish(e, removed, e.unmap(c.domain, iova(first + i), &removed)))
            return false;
    }
    return true;
}

// Called only after Disable Slot completes, before any backing is recycled.
bool release_slot_dma(Controller& c, Controller::Device& d) {
    auto release = [&](memory::PageAllocation& allocation, unsigned first) {
        if (!unmap_dma(c, first, allocation.count))
            return false;
        return !allocation.base || memory::free_pages(allocation);
    };
    if (!release_audio(c, d))
        return false;
    for (auto& hid : d.hid)
        if (!release(hid.input_dma, hid.input_page) || !release(hid.output_dma, hid.output_page))
            return false;
    return release(d.extra_bulk_dma, d.page + bulk_offset(d.extra_bulk_dma.count)) &&
           release(d.hid_dma, d.page + base_pages) && release(d.base_dma, d.page);
}

}

using namespace detail;

bool retain(size_t index, uint64_t bar, size_t bytes) {
    if (index >= pci::platform_inventory().count || !bar || bytes < 4096 || bytes > UINT32_MAX ||
        (bytes & (bytes - 1)) || (bar & (bytes - 1)) || bar > UINT64_MAX - bytes)
        return false;
    for (auto* c = controllers; c; c = c->next)
        if (c->index == index || c->physical == bar)
            return false;
    auto* storage = memory::allocate(sizeof(Controller), alignof(Controller));
    if (!storage)
        return false;
    auto& c = *new (storage) Controller{};
    *tail = &c;
    tail = &c.next;
    c.ordinal = count++;
    c.index = index;
    c.physical = bar;
    c.pages = bytes / 4096;
    return true;
}

bool enroll(iommu::Engine* engines, size_t n, const iommu::TakeoverPlan& plan, pci::Config config) {
    if (!inventory::configure(count))
        return false;
    for (auto* current = controllers; current; current = current->next) {
        auto& c = *current;
        const unsigned i = c.ordinal;
        const auto& inv = pci::platform_inventory();
        const auto& f = inv.functions[c.index];
        if (c.engine || (f.class_revision >> 8) != 0x0c0330 || !f.capabilities[pci::msi] ||
            f.ambiguous_capabilities)
            return false;
        // Resolve reservations for this requester, including bridge aliases.
        // A different device's RMRR does not grant this controller DMA access.
        const auto& fw = acpi::platform().io;
        const auto route = iommu::resolve_unreserved(fw, inv, config, c.index, c.source);
        if (route != iommu::ScopeError::none) {
            KLOG(error, "xhci", "route refused controller=%u error=%u", uint64_t(i),
                 uint64_t(route));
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
        const auto* ecam =
            pci::ecam_for_bus(fw.ecam, fw.ecam_count, f.address.segment, f.address.bus);
        uint64_t physical;
        if (!ecam || !pci::ecam_address(*ecam, f.address, 0, 4, physical))
            return false;
        c.config = memory::map_device({physical}, 1);
        c.mmio = memory::map_device({c.physical}, c.pages);
        if (!c.config.base || !c.mmio.base || !inspect(io(c).registers, c.capability) ||
            !xhci::protocols(io(c).registers, c.capability, c.protocols)) {
            KLOG(error, "xhci", "capability admission refused controller=%u BAR=%x", uint64_t(i),
                 c.physical);
            return false;
        }
        const unsigned pointer_pages = (c.capability.scratchpads + 511) / 512;
        const unsigned common = event_page + event_segments(c.capability) + 1 + pointer_pages +
                                c.capability.scratchpads;
        c.payload_page = ((common + 16) & ~15u) - 1;
        const auto slots = c.payload_page + storage::BulkOnly::payload_bytes / 4096;
        // iova(page) adds one page. Report buffers start on 16-KiB boundaries
        // so one Normal TRB cannot cross xHCI's 64-KiB buffer boundary.
        c.device_page = (slots + hid_report_pages) / hid_report_pages * hid_report_pages - 1;
        // Each USB 2 isochronous TD fits in one page. Reserve IOVA only,
        // mapping the packed buffers of active endpoints on demand. Stay
        // inside a 32-bit controller's window even at its last slot.
        c.iso_page = c.device_page + slot_stride * c.capability.slots;
        const auto count = endpoint_directions * c.capability.slots;
        c.iso_stride = 1 + IsoRing::capacity;
        if (!c.capability.address64 && count) {
            const auto available = ((1u << 20) - 1 - c.iso_page) / count;
            if (available < c.iso_stride)
                c.iso_stride = available;
        }
        const unsigned end_page = 1 + c.iso_page + c.iso_stride * count;
        if (!c.devices.allocate(c.capability.slots) ||
            !inventory::provision(i, c.capability.slots) || !c.engine ||
            !c.engine->attach(c.domain, c.source, (end_page + 511) / 512) ||
            !c.engine->block(c.domain))
            return false;
        KLOG(info, "xhci", "enrolled controller=%u requester=%x ports=%u scratchpads=%u",
             uint64_t(i), uint64_t(c.source.requester), uint64_t(c.capability.ports),
             uint64_t(c.capability.scratchpads));
    }
    return true;
}

bool startup_test(pci::Config transport, bool (*open_path)(iommu::Engine&, pci::Config, size_t)) {
    for (auto* current = controllers; current; current = current->next) {
        auto& c = *current;
        const unsigned i = c.ordinal;
        // Keep existing unit numbering on one- and two-controller boots.
        c.unit_stride = count > 2 ? count : 2;
        c.persistent = TUNIX_USB_BOOT;
        auto& e = *c.engine;
        if (open_path && !open_path(e, transport, c.index))
            return false;
        const auto& f = pci::platform_inventory().functions[c.index];
        auto* config = static_cast<volatile uint8_t*>(c.config.base);
        auto* command = reinterpret_cast<volatile uint16_t*>(config + 4);
        auto* msi = reinterpret_cast<volatile uint16_t*>(config + f.capabilities[pci::msi] + 2);
        // The handoff provider must retire firmware MSI-X before we select MSI.
        if (f.capabilities[pci::msix] &&
            (*reinterpret_cast<volatile uint16_t*>(config + f.capabilities[pci::msix] + 2) &
             0x8000))
            return false;
        if ((*command & 4) || (*msi & 1) || !(*msi & 128))
            return false;
        iommu::Engine::Completion prepared;
        if (!e.submission_mutex().lock())
            return false;
        if (!finish(e, prepared, e.prepare(c.domain, &prepared)))
            return false;
        if (!allocate_dma(c, c.dma, 0, c.device_page))
            return false;
        auto* bytes = static_cast<uint8_t*>(c.dma.base);
        const auto segments = event_segments(c.capability);
        const auto erst_page = event_page + segments;
        const auto scratch_page = erst_page + 1;
        if (!c.commands.initialize(reinterpret_cast<Trb*>(bytes + command_page * memory::page_size),
                                   iova(command_page), page_trbs) ||
            !c.events.initialize(reinterpret_cast<Trb*>(bytes + event_page * memory::page_size),
                                 iova(event_page), page_trbs, segments))
            return false;
        auto* dcbaa = reinterpret_cast<uint64_t*>(bytes);
        auto* erst = reinterpret_cast<uint64_t*>(bytes + erst_page * memory::page_size);
        for (unsigned segment = 0; segment < segments; ++segment) {
            erst[2 * segment] = iova(event_page + segment);
            erst[2 * segment + 1] = page_trbs;
        }
        if (c.capability.scratchpads) {
            dcbaa[0] = iova(scratch_page);
            auto* scratch = reinterpret_cast<uint64_t*>(bytes + scratch_page * memory::page_size);
            for (unsigned p = 0; p < c.capability.scratchpads; ++p)
                scratch[p] = iova(scratch_page + (c.capability.scratchpads + 511) / 512 + p);
        }
        if (!irq::create_message(c.message, interrupt, &c))
            return false;
        unsigned message_slot;
        if (!e.reserve_message_slot(c.source.requester, message_slot))
            return false;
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
                   {iova(dcbaa_page), iova(command_page), iova(event_page), iova(erst_page),
                    page_trbs, uint8_t(c.capability.slots), uint16_t(segments)},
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
            acknowledge(c);
            if (completed && __atomic_load_n(&c.interrupts, __ATOMIC_ACQUIRE))
                break;
            thread::sleep_until(clock::now() + 100000);
        } while (clock::now() < deadline);
        if (!completed || !__atomic_load_n(&c.interrupts, __ATOMIC_ACQUIRE)) {
            KLOG(error, "xhci", "command timed out: completed=%u interrupts=%u USBSTS=%x",
                 uint64_t(completed), uint64_t(__atomic_load_n(&c.interrupts, __ATOMIC_ACQUIRE)),
                 uint64_t(read(c, c.capability.operation + 4)));
            return false;
        }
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
