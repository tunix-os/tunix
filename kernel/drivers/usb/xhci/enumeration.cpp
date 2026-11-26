#include "internal.hpp"
#include <kernel/usb/xhci_context.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::usb::xhci::detail {
namespace {
bool descriptor(Controller& c, Controller::Device& d, uint16_t value, unsigned length,
                size_t& actual) {
    return control(c, d, {128, 6, value, 0, uint16_t(length)}, actual);
}
}

bool probe_device(Controller& c, DeviceRoute route, Speed rate, unsigned depth, unsigned& count) {
    if (depth > 5 || count == 64 || rate == Speed::unknown)
        return false;
    ++count;
    const auto& protocol = c.protocols.ports[route.root_port - 1];
    Trb done;
    if (!command(c, {0, 0, (9u << 10) | (uint32_t(protocol.slot_type) << 16)}, done))
        return false;
    const unsigned slot = done.control >> 24;
    if (!slot || slot > max_slots)
        return false;
    auto& d = c.devices[slot - 1];
    if (d.slot)
        return false;
    d.slot = slot;
    d.port = route.root_port;
    d.speed_id = route.speed_id;
    d.route = route;
    d.rate = rate;
    d.depth = depth;
    d.packet = rate == Speed::super ? 512 : rate == Speed::high ? 64 : 8;
    d.page = c.device_page + (slot - 1) * device_pages;
    auto* input = page(c, d.page);
    auto* data = page(c, d.page + 3);
    // The prior Disable Slot completed before this private diagnostic reuses
    // a slot. Its hardware-owned output context is now safe to clear.
    auto* output = reinterpret_cast<uint64_t*>(page(c, d.page + 1));
    for (unsigned i = 0; i < 4096 / 8; ++i)
        output[i] = 0;
    if (!d.ep0.initialize(reinterpret_cast<Trb*>(page(c, d.page + 2)), iova(d.page + 2), 256) ||
        !address_context(input, 4096, c.capability.context64, route, iova(d.page + 2), d.packet))
        return false;
    auto* dcbaa = reinterpret_cast<uint64_t*>(page(c, 0));
    dcbaa[slot] = iova(d.page + 1);
    if (!command(c, {iova(d.page), 0, (11u << 10) | (slot << 24)}, done))
        return false;
    size_t actual;
    if (!descriptor(c, d, 0x100, 8, actual) || actual != 8 || data[0] != 18 || data[1] != 1)
        return false;
    const unsigned packet = rate == Speed::super && data[7] == 9 ? 512 : data[7];
    if ((rate == Speed::low && packet != 8) || (rate == Speed::high && packet != 64) ||
        (rate == Speed::super ? packet != 512 :
                               packet != 8 && packet != 16 && packet != 32 && packet != 64))
        return false;
    if (packet != d.packet) {
        if (!address_context(input, 4096, c.capability.context64, route, iova(d.page + 2), packet))
            return false;
        reinterpret_cast<uint32_t*>(input)[1] = 2;
        if (!command(c, {iova(d.page), 0, (13u << 10) | (slot << 24)}, done))
            return false;
        d.packet = packet;
    }
    if (!descriptor(c, d, 0x100, 18, actual) || actual != 18 || data[0] != 18 || data[1] != 1)
        return false;
    const auto vendor = uint16_t(data[8] | unsigned(data[9]) << 8);
    const auto product = uint16_t(data[10] | unsigned(data[11]) << 8);
    // Publish even devices with no supported class driver. Descriptor bytes are
    // copied before the next transfer reuses this DMA staging page.
    tunix_usb_record observed{};
    observed.controller = c.ordinal;
    observed.route = route.route;
    observed.root_port = d.port;
    observed.slot = slot;
    observed.depth = depth;
    observed.vendor = vendor;
    observed.product = product;
    observed.usb_version = data[2] | uint16_t(data[3]) << 8;
    observed.revision = data[12] | uint16_t(data[13]) << 8;
    observed.device_class = data[4];
    observed.subclass = data[5];
    observed.protocol = data[6];
    observed.configurations = data[17];
    observed.speed_kbps = speed_kbps(protocol, d.speed_id, rate);
    observed.flags = TU_USB_DESCRIPTOR;
    d.observation = inventory::publish(observed);
    if (!d.observation)
        return false;
    if (!data[17] || !descriptor(c, d, 0x200, 9, actual) || actual != 9 || data[0] != 9 ||
        data[1] != 2)
        return false;
    const unsigned total = data[2] | unsigned(data[3]) << 8;
    if (total < 9 || total > 4096 || !descriptor(c, d, 0x200, total, actual) || actual != total)
        return false;
    Configuration configuration_data;
    if (!configuration(data, actual, configuration_data))
        return false;
    KLOG(info, "xhci", "USB device port=%u slot=%u vendor=%x product=%x config-bytes=%u route=%x",
         uint64_t(d.port), uint64_t(slot), uint64_t(vendor), uint64_t(product), uint64_t(total),
         uint64_t(route.route));
    if (rate != Speed::super && !hub_probe(c, d, configuration_data, depth, count))
        return false;
    if (c.persistent) {
        if (!prepare_storage(c, d, configuration_data))
            return false;
        if (!d.slot)
            return true; // A disconnected storage probe completed slot retirement.
        if (rate != Speed::super && !prepare_hid(c, d, configuration_data))
            return false;
        if (!inventory::update(d.observation,
                               TU_USB_DESCRIPTOR | TU_USB_READY | (d.hub ? TU_USB_HUB : 0)))
            return false;
        d.published = true;
        return true;
    }
    if (!report_probe(c, d, configuration_data))
        return false;
    d.retiring = true;
    const bool submitted = d.interrupt.pending();
    if (!command(c, {0, 0, (10u << 10) | (slot << 24)}, done))
        return false;
    if (submitted)
        KLOG(info, "xhci", "submitted interrupt retired by Disable Slot port=%u", uint64_t(d.port));
    dcbaa[slot] = 0;
    // There are no external references in this diagnostic. Only proven Disable
    // Slot completion permits reconstruction and storage reuse. Runtime clients
    // will additionally require generation-bound handles and closed admission.
    if (!inventory::withdraw(d.observation))
        return false;
    d.~Device();
    new (&d) Controller::Device;
    return true;
}

bool enumerate(Controller& c) {
    unsigned discovered = 0;
    for (unsigned port = 1; port <= c.capability.ports; ++port) {
        const auto& protocol = c.protocols.ports[port - 1];
        if (protocol.major != 2 && !(c.persistent && protocol.major == 3))
            continue;
        const auto at = c.capability.operation + 0x400 + (port - 1) * 16;
        auto status = read(c, at);
        if (!(status & 1))
            continue;
        if (protocol.major == 2 && !reset_port(io(c), c.capability, port, status))
            return false;
        thread::sleep_until(clock::now() + 10000000);
        status = read(c, at);
        if ((status & 3) != 3)
            continue;
        const auto speed_id = uint8_t((status >> 10) & 15);
        const auto rate = speed(protocol, speed_id);
        if (rate != Speed::unknown &&
            !probe_device(c, {0, uint8_t(port), speed_id}, rate, 0, discovered))
            return false;
    }
    KLOG(info, "xhci", "root descriptor probe complete devices=%u", uint64_t(discovered));
    return true;
}
}
