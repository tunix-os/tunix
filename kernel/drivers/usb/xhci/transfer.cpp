// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include <kernel/usb/xhci_completion.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>

namespace kernel::usb::xhci::detail {
bool wait_interrupt(Controller& c, uint64_t observed, uint64_t deadline) {
    struct Watch {
        Controller& controller;
        uint64_t observed;
    } watch{c, observed};

    return c.wake.wait(
               [](void* p) {
                   const auto& w = *static_cast<Watch*>(p);
                   return __atomic_load_n(&w.controller.interrupts, __ATOMIC_ACQUIRE) != w.observed;
               },
               &watch, deadline) == thread::WaitResult::ready;
}

bool set_configuration(Controller& c, Controller::Device& d, uint8_t value) {
    size_t actual;
    if (!d.configured && !control(c, d, {0, 9, value, 0, 0}, actual))
        return false;
    d.configured = true;
    return true;
}

void acknowledge(Controller& c) {
    const auto pointer = c.events.dequeue();
    write(c, c.capability.runtime + 0x38, uint32_t(pointer) | c.events.dequeue_segment() | 8);
    write(c, c.capability.runtime + 0x3c, uint32_t(pointer >> 32));
}

bool command(Controller& c, Trb request, Trb& completion) {
    completion = {};
    uint64_t ticket;
    if (!c.commands.submit(request, ticket))
        return false;
    asm volatile("sfence" ::: "memory");
    write(c, c.capability.doorbells, 0);
    const auto deadline = clock::now() + 1000000000ull;
    do {
        Trb event;
        for (unsigned budget = 0; budget < 256 && c.events.pop(event); ++budget) {
            acknowledge(c);
            const auto type = (event.control >> 10) & 63;
            if (type == 34)
                continue; // Enumeration rereads live port state before publication.
            if (c.persistent && type == 32) {
                if (!runtime_event(c, event))
                    return false;
                continue;
            }
            if (type == 32) {
                const unsigned slot = event.control >> 24;
                if (!slot || slot > c.devices.size)
                    return false;
                const auto& d = c.devices[slot - 1];
                const unsigned endpoint = (event.control >> 16) & 31;
                if (disabled_doorbell(event, d.retiring, slot, d.interrupt_index) ||
                    disabled_doorbell(event, d.retiring, slot, 1)) {
                    KLOG(info, "xhci",
                         "closing endpoint rejected an in-flight doorbell slot=%u endpoint=%u",
                         uint64_t(slot), uint64_t(endpoint));
                    continue;
                }
                // Closing admission does not retire DMA. Drain only events
                // attributable to this retiring slot while waiting for its
                // Disable Slot completion. Unknown pointers remain fatal.
                if (!d.retiring || (event.control & 4) ||
                    !((endpoint == 1 && d.ep0.owns(event.parameter)) ||
                      (endpoint == d.interrupt_index && d.interrupt.owns(event.parameter)))) {
                    KLOG(error, "xhci",
                         "retirement event rejected slot=%u endpoint=%u code=%u pointer=%x",
                         uint64_t(slot), uint64_t(endpoint), uint64_t(event.status >> 24),
                         event.parameter);
                    return false;
                }
                continue;
            }
            if (type != 33 || event.parameter != ticket || !c.commands.complete(ticket)) {
                KLOG(error, "xhci", "command event rejected type=%u code=%u pointer=%x ticket=%x",
                     uint64_t(type), uint64_t(event.status >> 24), event.parameter, ticket);
                return false;
            }
            completion = event;
            if ((event.status >> 24) != 1) {
                KLOG(error, "xhci", "command type=%u completion=%u slot=%u",
                     uint64_t((request.control >> 10) & 63), uint64_t(event.status >> 24),
                     uint64_t(event.control >> 24));
                return false;
            }
            return true;
        }
        thread::sleep_until(clock::now() + 100000);
    } while (clock::now() < deadline);
    KLOG(error, "xhci", "command timed out type=%u; backing retained",
         uint64_t((request.control >> 10) & 63));
    return false;
}

bool control(Controller& c, Controller::Device& device, Setup setup, size_t& actual,
             bool* stalled) {
    if (stalled)
        *stalled = false;
    actual = 0;
    const bool large_payload = setup.length > 4096;
    const bool supports_large =
        (setup.type == 128 && setup.request == 6 && (setup.value >> 8) == 2) ||
        (setup.type == 0x21 && setup.request == 9 && (setup.value >> 8) == 2 &&
         setup.length <= tunix::hid::report_bytes);
    if ((large_payload && !supports_large) || !device.slot)
        return false;
    const bool in = setup.type & 128;
    const uint64_t packet = setup.type | (uint64_t(setup.request) << 8) |
                            (uint64_t(setup.value) << 16) | (uint64_t(setup.index) << 32) |
                            (uint64_t(setup.length) << 48);
    // Setup, data and status are separate TDs in an xHCI control transfer.
    // Publish the entire transfer as one batch, with IOC on data and status.
    Trb trbs[3]{{packet, 8, (2u << 10) | (1u << 6) | (setup.length ? (in ? 3u : 2u) << 16 : 0)}};
    unsigned count = 1;
    if (setup.length)
        trbs[count++] = {iova(large_payload ? c.payload_page : device.page + 3), setup.length,
                         (3u << 10) | (in ? 1u << 16 : 0) | (1u << 5) | (1u << 2)};
    trbs[count++] = {0, 0, (4u << 10) | (1u << 5) | ((!setup.length || !in) ? 1u << 16 : 0)};
    uint64_t terminal;
    if (!device.ep0.submit(trbs, count, terminal))
        return false;
    asm volatile("sfence" ::: "memory");
    write(c, c.capability.doorbells + device.slot * 4, 1);
    const auto deadline = clock::now() + 1000000000ull;
    bool data_seen = !setup.length;
    do {
        Trb event;
        for (unsigned budget = 0; budget < 256 && c.events.pop(event); ++budget) {
            acknowledge(c);
            const auto type = (event.control >> 10) & 63;
            if (type == 34)
                continue;
            if (c.persistent && type == 32 && ((event.control >> 16) & 31) != 1) {
                if (!runtime_event(c, event) || device.retiring)
                    return false;
                continue;
            }
            if (retire_disconnected_transfer(c, device, event, device.ep0, 1))
                return false; // Caller sees retiring; pending DMA remains pinned.
            const auto code = event.status >> 24;
            // A single-LUN BOT device may STALL GET_MAX_LUN. Fence the entire
            // control submission before the caller reuses EP0 or its DMA page.
            if (stalled && type == 32 && code == 6 && (event.control >> 24) == device.slot &&
                ((event.control >> 16) & 31) == 1 && !(event.control & 4) &&
                device.ep0.owns(event.parameter)) {
                const uint32_t target = (uint32_t(device.slot) << 24) | (1u << 16);
                Trb done;
                if (!command(c, {0, 0, target | (14u << 10)}, done) ||
                    !command(c, {device.ep0.next_dequeue(), 0, target | (16u << 10)}, done) ||
                    !device.ep0.complete(terminal))
                    return false;
                *stalled = true;
                return true;
            }
            if (type != 32 || (event.control >> 24) != device.slot ||
                ((event.control >> 16) & 31) != 1 || (event.control & 4) ||
                !device.ep0.owns(event.parameter) || (code != 1 && code != 13)) {
                KLOG(error, "xhci", "control failed slot=%u event=%u code=%u pointer=%x",
                     uint64_t(device.slot), uint64_t(type), uint64_t(code), event.parameter);
                return false; // Timeout/error does not retire the submitted transfer.
            }
            if (event.parameter == terminal) {
                if (code != 1 || !data_seen || !device.ep0.complete(terminal)) {
                    KLOG(error, "xhci", "control terminal rejected code=%u data-seen=%u",
                         uint64_t(code), uint64_t(data_seen));
                    return false;
                }
                return true;
            }
            if (event.parameter != device.ep0.pointer(1) || data_seen || !setup.length ||
                (event.status & 0xffffff) > setup.length) {
                KLOG(error, "xhci",
                     "control data rejected pointer=%x expected=%x seen=%u length=%u",
                     event.parameter, device.ep0.pointer(1), uint64_t(data_seen),
                     uint64_t(setup.length));
                return false;
            }
            actual = setup.length - (event.status & 0xffffff);
            data_seen = true;
        }
        thread::sleep_until(clock::now() + 100000);
    } while (clock::now() < deadline);
    KLOG(error, "xhci", "control timeout slot=%u; backing retained", uint64_t(device.slot));
    return false;
}
}
