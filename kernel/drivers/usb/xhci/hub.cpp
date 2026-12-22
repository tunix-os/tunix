// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>

namespace kernel::usb::xhci::detail {
namespace {
bool port_status(Controller& c, Controller::Device& hub, unsigned port, uint32_t& status) {
    size_t actual;
    if (!control(c, hub, {0xa3, 0, 0, uint16_t(port), 4}, actual) || actual != 4)
        return false;
    const auto* b = page(c, hub.page + 3);
    status =
        uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24);
    return true;
}

bool feature(Controller& c, Controller::Device& hub, unsigned port, unsigned feature, bool set) {
    size_t ignored;
    return control(c, hub, {0x23, uint8_t(set ? 3 : 1), uint16_t(feature), uint16_t(port), 0},
                   ignored);
}
}

bool hub_probe(Controller& c, Controller::Device& hub, const Configuration& config, unsigned depth,
               unsigned& count) {
    const AlternateDescription* interface = nullptr;
    for (unsigned i = 0; i < config.alternate_count; ++i) {
        const auto& a = config.alternates[i];
        if (!a.initial || a.device_class != 9)
            continue;
        if (interface)
            return false;
        interface = &a;
    }
    if (!interface)
        return true;
    // The slot route has five downstream-port nibbles. A device at the
    // last tier is addressable, but a hub there cannot route any children.
    // Leave its interface unbound so other ports on the controller still run.
    if (depth >= 5) {
        KLOG(warning, "xhci", "hub at final route tier left unbound slot=%u", uint64_t(hub.slot));
        return true;
    }
    hub.hub = true;
    if ((hub.rate != Speed::high && hub.rate != Speed::full) || interface->protocol > 2)
        return false;
    size_t actual;
    // Linux probes the hub interface after configuration; its class descriptor
    // and port controls are only required to work in the Configured state.
    // USB 2 hubs expose at most 31 downstream ports. As in Linux get_hub_descriptor,
    // require the removable-port bitmap but tolerate a short legacy power mask.
    constexpr unsigned descriptor_bytes = 7 + 2 * 4;
    if (!set_configuration(c, hub, config.value) ||
        !control(c, hub, {0xa0, 6, 0x2900, 0, descriptor_bytes}, actual) || actual < 9)
        return false;
    auto* data = page(c, hub.page + 3);
    const unsigned ports = data[2];
    if (data[1] != 0x29 || !ports || ports > 31 || actual < 7 + ports / 8 + 1)
        return false;
    const unsigned characteristics = data[3] | unsigned(data[4]) << 8;
    const unsigned power_delay = data[5] * 2;
    const bool multiple = hub.rate == Speed::high && interface->protocol == 2;
    auto* input = reinterpret_cast<uint32_t*>(page(c, hub.page));
    const auto* output = reinterpret_cast<uint32_t*>(page(c, hub.page + 1));
    const unsigned stride = c.capability.context64 ? 16 : 8;
    for (unsigned i = 0; i < 33 * stride; ++i)
        input[i] = 0;
    input[1] = 1;
    input[stride] = (output[0] & 0x00ffffff) | (1u << 26) | (1u << 27) |
                    (multiple ? 1u << 25 : output[0] & (1u << 25));
    input[stride + 1] = (output[1] & 0xffffff) | (ports << 24);
    input[stride + 2] =
        output[2] | (hub.rate == Speed::high ? ((characteristics >> 5) & 3) << 16 : 0);
    Trb done;
    if (!command(c, {iova(hub.page), 0, (12u << 10) | (uint32_t(hub.slot) << 24)}, done))
        return false;
    for (unsigned port = 1; port <= ports; ++port)
        if (!feature(c, hub, port, 8, true))
            return false;
    // External hub power must settle before downstream reset. Linux uses
    // the advertised power-good interval with a 100-ms floor for external hubs.
    thread::sleep_until(clock::now() + uint64_t(power_delay < 100 ? 100 : power_delay) * 1000000);
    KLOG(info, "xhci", "USB 2 hub configured slot=%u ports=%u depth=%u", uint64_t(hub.slot),
         uint64_t(ports), uint64_t(depth));
    hub.hub_ports = ports;
    hub.multiple_tt = multiple;
    return scan_hub(c, hub, count);
}

bool scan_hub(Controller& c, Controller::Device& hub, unsigned& count) {
    const auto ports = hub.hub_ports, depth = hub.depth;
    const bool multiple = hub.multiple_tt;
    for (unsigned port = 1; port <= ports; ++port) {
        uint32_t status;
        if (!port_status(c, hub, port, status))
            return false;
        const uint32_t child_path = hub.route.topology | (port << (5 * depth));
        bool present = false;
        unsigned occupied = 0;
        for (const auto& d : c.devices) {
            occupied += d.slot != 0;
            present |= d.slot && d.port == hub.port && d.depth == depth + 1 &&
                       d.route.topology == child_path;
        }
        if (!(status & 1)) {
            if (present && !retire_subtree(c, hub.port, child_path, depth + 1))
                return false;
            continue;
        }
        if (present || occupied == c.devices.size)
            continue;
        if ((status & 8) || !feature(c, hub, port, 4, true))
            return false;
        const auto deadline = clock::now() + 250000000;
        do {
            thread::sleep_until(clock::now() + 1000000);
            if (!port_status(c, hub, port, status) || !(status & 1) || (status & 8))
                return false;
            if ((status & 2) && !(status & 16) && (status & (1u << 20)))
                break;
        } while (clock::now() < deadline);
        if (!(status & 2) || (status & 16) || !(status & (1u << 20)) ||
            !feature(c, hub, port, 20, false))
            return false;
        thread::sleep_until(clock::now() + 10000000);
        if (!port_status(c, hub, port, status) || (status & 3) != 3)
            return false;
        const auto rate = status & (1u << 9)    ? Speed::low
                          : status & (1u << 10) ? Speed::high
                                                : Speed::full;
        if (rate == Speed::high && hub.rate != Speed::high)
            return false;
        DeviceRoute route{hub.route.route | ((port < 15 ? port : 15) << (4 * depth)), hub.port, 0};
        route.topology = child_path;
        const auto& protocol = c.protocols.ports[hub.port - 1];
        for (unsigned id = 1; id <= 15; ++id) {
            if (speed(protocol, id) != rate)
                continue;
            if (route.speed_id)
                return false;
            route.speed_id = id;
        }
        if (!route.speed_id)
            return false;
        if (rate != Speed::high) {
            route.tt_slot = hub.rate == Speed::high ? hub.slot : hub.route.tt_slot;
            route.tt_port = hub.rate == Speed::high ? port : hub.route.tt_port;
            route.multiple_tt = hub.rate == Speed::high ? multiple : hub.route.multiple_tt;
        }
        if (!probe_device(c, route, rate, depth + 1, count, hub.tree.record.id, port))
            return false;
    }
    return true;
}
}
