// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include <kernel/usb/xhci_completion.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>
#include <new>
#include <tunix/abi.h>
#include <tunix/internal/hid_geometry.hpp>

namespace kernel::usb::xhci::detail {
namespace {
void close_device(Controller& c, Controller::Device& d) {
    if (d.retiring)
        return;
    KLOG(info, "usb", "retiring controller=%u slot=%u port=%u route=%x", uint64_t(c.ordinal),
         uint64_t(d.slot), uint64_t(d.port), uint64_t(d.route.route));
    d.retiring = true;
    devtree::change(d.tree, TU_DEV_F_REMOVING | (d.hub ? TU_DEV_F_HUB : 0), TU_DEV_REMOVING);
    close_storage(d);
    close_audio(d);
    if (d.observation)
        inventory::update(d.observation,
                          TU_USB_DESCRIPTOR | TU_USB_RETAINED | (d.hub ? TU_USB_HUB : 0));
    for (auto& h : d.hid)
        if (h.active)
            runtime::withdraw(h.handle);
}

}

// Close every member before draining events: no sibling on an unplugged root
// port may publish another report or ring its doorbell while retirement waits.
void close_root(Controller& c, unsigned port) {
    for (auto& d : c.devices)
        if (d.slot && d.port == port)
            close_device(c, d);
}

namespace {
bool arm(Controller& c, Controller::Device& d, Controller::Device::Hid& h) {
    const Trb request{iova(h.input_page), h.bytes, (1u << 10) | (1u << 5) | (1u << 2)};
    uint64_t ignored;
    if (!h.ring.submit(&request, 1, ignored))
        return false;
    asm volatile("sfence" ::: "memory");
    write(c, c.capability.doorbells + d.slot * 4, h.endpoint);
    return true;
}
}

bool prepare_hid(Controller& c, Controller::Device& d, const Configuration& config) {
    if (d.hub)
        return true;
    unsigned possible = 0, ring_pages = 0;
    for (unsigned a = 0; a < config.alternate_count; ++a) {
        const auto& alt = config.alternates[a];
        if (supported_hid(alt) && alt.interrupt_endpoint(true)) {
            ++possible;
            ring_pages += 1 + bool(alt.interrupt_endpoint(false));
        }
    }
    if (!possible)
        return true;
    OwnedArray<runtime::Description> descriptions;
    if (!descriptions.allocate(possible) || !d.hid.allocate(possible) ||
        !allocate_dma(c, d.hid_dma, d.page + base_pages, ring_pages))
        return false;
    unsigned count = 0, next_ring = d.page + base_pages;
    for (unsigned a = 0; a < config.alternate_count; ++a) {
        const auto& interface = config.alternates[a];
        if (!supported_hid(interface))
            continue;
        const auto* endpoint = interface.interrupt_endpoint(true);
        const auto* output_endpoint = interface.interrupt_endpoint(false);
        if (!endpoint)
            continue;
        auto& description = descriptions[count];
        description.number = interface.number;
        description.subclass = interface.subclass;
        description.protocol = interface.protocol;
        description.endpoint = endpoint->address;
        description.packet_bytes = endpoint->packet & 0x7ff;
        description.report_bytes = interface.report_bytes;
        auto& h = d.hid[count];
        h.endpoint = (endpoint->address & 15) * 2 + 1;
        h.input_page = d.page + hid_buffer_base + count * 2 * hid_report_pages;
        h.output_page = h.input_page + hid_report_pages;
        h.interface_number = interface.number;
        const auto ring = next_ring++;
        if (!h.ring.initialize(reinterpret_cast<Trb*>(page(c, ring)), iova(ring), 256) ||
            !interrupt_context(page(c, d.page), 4096, c.capability.context64, page(c, d.page + 1),
                               d.rate, *endpoint, iova(ring)))
            return false;
        Trb done;
        if (!command(c, {iova(d.page), 0, (12u << 10) | (uint32_t(d.slot) << 24)}, done))
            return false;
        if (output_endpoint) {
            h.output_endpoint = (output_endpoint->address & 15) * 2;
            const auto ring = next_ring++;
            if (!h.output.initialize(reinterpret_cast<Trb*>(page(c, ring)), iova(ring), 256) ||
                !interrupt_context(page(c, d.page), 4096, c.capability.context64,
                                   page(c, d.page + 1), d.rate, *output_endpoint, iova(ring)) ||
                !command(c, {iova(d.page), 0, (12u << 10) | (uint32_t(d.slot) << 24)}, done))
                return false;
        }
        ++count;
    }
    if (!count)
        return true;
    size_t actual;
    if (!set_configuration(c, d, config.value))
        return false;
    // Interface-recipient HID requests require the device configuration to be
    // selected. Physical composite gadgets reject them in Addressed state.
    for (unsigned i = 0; i < count; ++i) {
        auto& description = descriptions[i];
        if (!control(c, d, {0x81, 6, 0x2200, description.number, description.report_bytes},
                     actual) ||
            actual != description.report_bytes)
            return false;
        const auto* bytes = page(c, d.page + 3);
        for (unsigned n = 0; n < actual; ++n)
            description.descriptor[n] = bytes[n];
        auto& h = d.hid[i];
        tunix::hid::ReportGeometry geometry;
        if (!tunix::hid::report_geometry(bytes, actual, geometry)) {
            KLOG(info, "usb", "HID report size rejected slot=%u interface=%u", uint64_t(d.slot),
                 uint64_t(description.number));
            continue;
        }
        // Keep room for the endpoint packet as well as multi-packet reports.
        h.bytes =
            geometry.input > description.packet_bytes ? geometry.input : description.packet_bytes;
        h.output_bytes = geometry.output;
        description.packet_bytes = h.bytes;
        description.output_bytes = h.output_bytes;
        if (!allocate_dma(c, h.input_dma, h.input_page, (h.bytes + 4095) / 4096) ||
            (h.output_endpoint && h.output_bytes &&
             !allocate_dma(c, h.output_dma, h.output_page, (h.output_bytes + 4095) / 4096)))
            return false;
    }
    // Publish only after every selected interface is configured. The kernel
    // transports report bytes unchanged; userspace owns HID interpretation.
    for (unsigned i = 0; i < count; ++i) {
        auto& h = d.hid[i];
        if (!h.input_dma.base)
            continue;
        const runtime::OutputRoute route{c.ordinal, d.slot, uint8_t(i), h.output_endpoint != 0};
        if (!runtime::publish_usb(route, descriptions[i], h.handle, d.tree.record.id)) {
            for (unsigned j = 0; j < i; ++j)
                if (d.hid[j].active)
                    runtime::withdraw(d.hid[j].handle);
            return false;
        }
        h.active = true;
        KLOG(info, "usb", "interface ready index=%u generation=%u port=%u route=%x protocol=%u",
             uint64_t(h.handle.index), h.handle.generation, uint64_t(d.port),
             uint64_t(d.route.route), uint64_t(descriptions[i].protocol));
    }
    for (unsigned i = 0; i < count; ++i)
        if (d.hid[i].active && !arm(c, d, d.hid[i]))
            return false;
    KLOG(info, "usb", "HID interfaces published controller=%u slot=%u count=%u",
         uint64_t(c.ordinal), uint64_t(d.slot), uint64_t(count));
    return true;
}

bool retire_disconnected_transfer(Controller& c, Controller::Device& d, const Trb& event,
                                  const TransferRing& ring, unsigned endpoint) {
    if (!c.persistent || !d.slot || !d.port || d.port > c.capability.ports)
        return false;
    const auto status = read(c, c.capability.operation + 0x400 + (d.port - 1) * 16);
    if (!disconnected_transfer(event, d.slot, endpoint, ring.owns(event.parameter), status))
        return false;
    if (!d.retiring)
        KLOG(
            info, "usb",
            "disconnect completion controller=%u slot=%u endpoint=%u code=%u portsc=%x; retaining backing until Disable Slot",
            uint64_t(c.ordinal), uint64_t(d.slot), uint64_t(endpoint), uint64_t(event.status >> 24),
            uint64_t(status));
    close_root(c, d.port);
    return true;
}

bool runtime_event(Controller& c, const Trb& event) {
    const unsigned slot = event.control >> 24;
    const unsigned endpoint = (event.control >> 16) & 31;
    auto rejected = [&](const char* reason) {
        const auto* device = slot && slot <= c.devices.size ? &c.devices[slot - 1] : nullptr;
        const unsigned port = device ? device->port : 0;
        const auto status = port && port <= c.capability.ports
                                ? read(c, c.capability.operation + 0x400 + (port - 1) * 16)
                                : 0;
        KLOG(
            error, "usb",
            "transfer rejected reason=%s controller=%u slot=%u endpoint=%u type=%u code=%u residual=%u pointer=%x control=%x port=%u portsc=%x retiring=%u",
            reason, uint64_t(c.ordinal), uint64_t(slot), uint64_t(endpoint),
            uint64_t((event.control >> 10) & 63), uint64_t(event.status >> 24),
            uint64_t(event.status & 0xffffff), event.parameter, uint64_t(event.control),
            uint64_t(port), uint64_t(status), uint64_t(device && device->retiring));
        return false;
    };
    if (((event.control >> 10) & 63) != 32 || !slot || slot > c.devices.size || (event.control & 4))
        return rejected("event-shape");
    auto& d = c.devices[slot - 1];
    if (d.slot != slot)
        return rejected("slot-identity");
    // Control/OUT transfers can finish while Disable Slot is outstanding too.
    if (d.retiring && endpoint == 1 &&
        (d.ep0.owns(event.parameter) || disabled_doorbell(event, true, slot, 1)))
        return true;
    if (d.isochronous) {
        bool matched;
        if (!handle_iso(c, d, event, matched))
            return rejected("isochronous completion");
        if (matched)
            return true;
    }
    for (auto& interface : d.storage_interfaces) {
        for (auto& ep : interface.bulk) {
            if (ep.address && ep.index() == endpoint && d.retiring &&
                (ep.ring.owns(event.parameter) || disabled_doorbell(event, true, slot, endpoint)))
                return true;
        }
    }
    for (auto& h : d.hid) {
        if (h.active && (disabled_doorbell(event, d.retiring, slot, h.endpoint) ||
                         disabled_doorbell(event, d.retiring, slot, h.output_endpoint)))
            return true;
        if (d.retiring && h.active && h.output_endpoint == endpoint &&
            h.output.owns(event.parameter))
            return true;
        if (!h.active || h.endpoint != endpoint)
            continue;
        if (!h.ring.owns(event.parameter))
            return rejected("ring-ownership");
        if (d.retiring || retire_disconnected_transfer(c, d, event, h.ring, h.endpoint))
            return true;
        const unsigned code = event.status >> 24, residual = event.status & 0xffffff;
        if ((code != 1 && code != 13) || residual > h.bytes || !h.ring.complete(event.parameter))
            return rejected("completion");
        const unsigned bytes = h.bytes - residual;
        if (bytes && !runtime::report(h.handle, static_cast<uint8_t*>(h.input_dma.base), bytes))
            return rejected("report-publication");
        if (bytes && TUNIX_USB_RUNTIME_TEST)
            KLOG(info, "usb-test", "report generation=%u bytes=%u total=%u", h.handle.generation,
                 uint64_t(bytes), ++h.reports);
        return arm(c, d, h) || rejected("rearm");
    }
    return rejected("endpoint-identity");
}

bool retire(Controller& c, Controller::Device& d) {
    if (!d.slot)
        return true;
    close_device(c, d);
    Trb completion;
    if (!command(c, {0, 0, (10u << 10) | (uint32_t(d.slot) << 24)}, completion))
        return false;
    reinterpret_cast<uint64_t*>(page(c, 0))[d.slot] = 0;
    KLOG(info, "usb", "slot retired controller=%u slot=%u route=%x", uint64_t(c.ordinal),
         uint64_t(d.slot), uint64_t(d.route.route));
    if (d.observation && !inventory::withdraw(d.observation))
        return false;
    devtree::remove(d.tree);
    if (!release_slot_dma(c, d))
        return false;
    d.~Device();
    new (&d) Controller::Device;
    return true;
}

bool retire_subtree(Controller& c, unsigned port, uint32_t route, unsigned depth) {
    if (depth > 5)
        return false;
    const uint32_t mask = depth ? (1u << (depth * 5)) - 1 : 0;
    for (int level = 5; level >= int(depth); --level)
        for (auto& d : c.devices)
            if (d.slot && d.depth == unsigned(level) && d.port == port &&
                (d.route.topology & mask) == route && !retire(c, d))
                return false;
    return true;
}

namespace {
bool send_output(Controller& c, const runtime::Output& request, long& result) {
    result = -TU_ENODEV;
    // An old completion may race detach and slot reuse. The private route
    // locates the candidate in O(1); the full live handle authorizes delivery.
    if (!request.route.slot || request.route.slot > c.devices.size)
        return true;
    auto& d = c.devices[request.route.slot - 1];
    if (!d.published || d.retiring || request.route.hid >= d.hid.size)
        return true;
    auto& h = d.hid[request.route.hid];
    if (!h.active || h.handle.index != request.interface.index ||
        h.handle.generation != request.interface.generation)
        return true;
    if (request.bytes > h.output_bytes) {
        result = -TU_EMSGSIZE;
        return true;
    }
    if (!h.output_endpoint) {
        auto* data = page(c, request.bytes > 4096 ? c.payload_page : d.page + 3);
        __builtin_memcpy(data, request.data, request.bytes);
        size_t actual;
        const bool completed = control(
            c, d, {0x21, 9, uint16_t(0x200 | request.report_id), h.interface_number, request.bytes},
            actual);
        result = d.retiring ? -TU_ENODEV : completed && actual == request.bytes ? 0 : -TU_EIO;
        return completed || d.retiring;
    }
    __builtin_memcpy(h.output_dma.base, request.data, request.bytes);
    const Trb transfer{iova(h.output_page), request.bytes, (1u << 10) | (1u << 5)};
    uint64_t ticket;
    if (!h.output.submit(&transfer, 1, ticket))
        return false;
    asm volatile("sfence" ::: "memory");
    write(c, c.capability.doorbells + d.slot * 4, h.output_endpoint);
    const auto deadline = clock::now() + 1000000000ull;
    do {
        Trb event;
        for (unsigned budget = 0; budget < 256 && c.events.pop(event); ++budget) {
            acknowledge(c);
            const unsigned type = (event.control >> 10) & 63;
            if (type == 34)
                continue;
            if (type == 32 && (event.control >> 24) == d.slot &&
                ((event.control >> 16) & 31) == h.output_endpoint) {
                if (retire_disconnected_transfer(c, d, event, h.output, h.output_endpoint)) {
                    result = -TU_ENODEV;
                    return true;
                }
                if ((event.control & 4) || event.parameter != ticket || (event.status >> 24) != 1 ||
                    (event.status & 0xffffff) || !h.output.complete(ticket))
                    return false;
                result = 0;
                return true;
            }
            if (!runtime_event(c, event))
                return false;
            if (d.retiring) {
                result = -TU_ENODEV;
                return true;
            }
        }
        thread::sleep_until(clock::now() + 100000);
    } while (clock::now() < deadline);
    return false;
}

bool scan_ports(Controller&);

bool scan(Controller& c, bool topology) {
    // Root-port disconnect observation precedes event draining, but each owned
    // completion rechecks it too: the cable may be removed between these steps.
    for (auto& d : c.devices)
        if (d.slot && d.port && !(read(c, c.capability.operation + 0x400 + (d.port - 1) * 16) & 1))
            close_root(c, d.port);
    Trb event;
    for (unsigned budget = 0; budget < 256 && c.events.pop(event); ++budget) {
        acknowledge(c);
        if (((event.control >> 10) & 63) != 34 && !runtime_event(c, event))
            return false;
    }
    // A rapid reconnect does not undo closure. Finish the old incarnation's
    // Disable Slot, deepest descendants first, before enumerating a replacement.
    for (int depth = 5; depth >= 0; --depth)
        for (auto& d : c.devices)
            if (d.slot && d.retiring && d.depth == unsigned(depth) && !retire(c, d))
                return false;
    if (topology && !scan_ports(c))
        return false;
    // Bound class work per turn so a busy service cannot starve port retirement.
    for (unsigned budget = 0; budget < 4; ++budget) {
        runtime::Output request;
        if (!runtime::output_take(c.ordinal, request))
            break;
        long result = -TU_EIO;
        const bool safe = send_output(c, request, result);
        runtime::output_complete(request.ticket, safe ? result : -TU_EIO);
        if (!safe)
            return false;
    }
    return true;
}

bool scan_ports(Controller& c) {
    for (unsigned port = 1; port <= c.capability.ports; ++port) {
        const auto& protocol = c.protocols.ports[port - 1];
        if (protocol.major != 2 && protocol.major != 3)
            continue;
        bool present = false;
        unsigned occupied = 0;
        for (const auto& d : c.devices) {
            occupied += d.slot != 0;
            present |= d.slot && d.port == port && !d.route.route;
        }
        const auto at = c.capability.operation + 0x400 + (port - 1) * 16;
        auto status = read(c, at);
        if (!(status & 1)) {
            if (present && !retire_subtree(c, port, 0, 0))
                return false;
            continue;
        }
        if (present || occupied == c.devices.size)
            continue;
        // Debounce a newly attached root device before publishing any identity.
        thread::sleep_until(clock::now() + 100000000);
        if (!(read(c, at) & 1))
            continue;
        if (protocol.major == 2 && !reset_port(io(c), c.capability, port, status))
            return false;
        thread::sleep_until(clock::now() + 10000000);
        status = read(c, at);
        if ((status & 3) != 3)
            continue;
        const auto speed_id = uint8_t((status >> 10) & 15);
        unsigned count = 0;
        const auto rate = speed(protocol, speed_id);
        if (rate != Speed::unknown &&
            !probe_device(c, {0, uint8_t(port), speed_id}, rate, 0, count))
            return false;
    }
    for (auto& d : c.devices) {
        if (!d.slot || !d.hub || !d.published || d.retiring)
            continue;
        unsigned count = 0;
        if (!scan_hub(c, d, count))
            return false;
    }
    return true;
}
}

void worker(void* context) {
    thread::verify_migratable_worker("xhci");
    auto& c = *static_cast<Controller*>(context);
    KLOG(info, "usb", "controller worker ready controller=%u", uint64_t(c.ordinal));
    uint64_t next_topology = 0;
    for (;;) {
        const auto interrupts = __atomic_load_n(&c.interrupts, __ATOMIC_ACQUIRE);
        const auto work = __atomic_load_n(&c.service_work, __ATOMIC_ACQUIRE);
        const auto now = clock::now();
        const bool topology = now >= next_topology;
        if (topology)
            next_topology = now + 100000000;
        bool worked;
        if (!scan(c, topology) || !service_audio(c) || !service_storage(c, worked))
            break;
        if (worked)
            continue;

        struct Watch {
            Controller& controller;
            uint64_t interrupts, work;
        } watch{c, interrupts, work};

        c.wake.wait(
            [](void* p) {
                const auto& w = *static_cast<Watch*>(p);
                return __atomic_load_n(&w.controller.interrupts, __ATOMIC_ACQUIRE) !=
                           w.interrupts ||
                       __atomic_load_n(&w.controller.service_work, __ATOMIC_ACQUIRE) != w.work;
            },
            &watch, next_topology);
    }
    for (auto& d : c.devices) {
        close_audio(d);
        close_storage(d);
    }
    inventory::controller(c.ordinal, false);
    for (auto& d : c.devices)
        if (d.observation)
            inventory::update(d.observation,
                              TU_USB_DESCRIPTOR | TU_USB_RETAINED | (d.hub ? TU_USB_HUB : 0));
    for (auto& d : c.devices)
        devtree::change(d.tree, TU_DEV_F_FAULT | (d.hub ? TU_DEV_F_HUB : 0), TU_DEV_FAULT);
    // Unknown completion or uncertain retirement closes all interface authority.
    // Keep every DMA page, domain and IRQ object: failure never means reuse.
    for (auto& d : c.devices)
        for (auto& h : d.hid)
            if (h.active)
                runtime::withdraw(h.handle);
    write(c, c.capability.operation, 0);
    auto* config = static_cast<volatile uint8_t*>(c.config.base);
    auto* command = reinterpret_cast<volatile uint16_t*>(config + 4);
    *command = *command & ~4u;
    KLOG(error, "usb",
         "controller contained; all interfaces closed and DMA backing retained controller=%u",
         uint64_t(c.ordinal));
}
}
