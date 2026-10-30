#include <kernel/usb/xhci_context.hpp>

namespace kernel::usb::xhci {
bool address_context(void* buffer, size_t bytes, bool wide, DeviceRoute route, uint64_t ep0_ring,
                     uint16_t max_packet) {
    const size_t stride = wide ? 64 : 32;
    if (!buffer || (uintptr_t(buffer) & 63) || bytes < 33 * stride || !route.root_port ||
        !route.speed_id || route.speed_id > 15 || route.route > 0xfffff ||
        bool(route.tt_slot) != bool(route.tt_port) || !ep0_ring || (ep0_ring & 15) ||
        (max_packet != 8 && max_packet != 16 && max_packet != 32 && max_packet != 64 &&
         max_packet != 512))
        return false;
    // Route strings cannot skip an ancestor; saturation to port 15 is the
    // caller's job after validating the actual hub port number.
    bool ended = false;
    for (unsigned depth = 0; depth < 5; ++depth) {
        const auto port = (route.route >> (depth * 4)) & 15;
        if (ended && port)
            return false;
        ended |= port == 0;
    }
    auto* words = static_cast<uint32_t*>(buffer);
    for (size_t i = 0; i < 33 * stride / 4; ++i)
        words[i] = 0;
    words[1] = 3; // Add Slot and endpoint zero, no Drop flags.
    auto* slot = words + stride / 4;
    slot[0] = route.route | (uint32_t(route.speed_id) << 20) | (1u << 27);
    slot[1] = uint32_t(route.root_port) << 16;
    slot[2] = route.tt_slot | (uint32_t(route.tt_port) << 8);
    auto* endpoint = words + 2 * stride / 4;
    endpoint[1] = (3u << 1) | (4u << 3) | (uint32_t(max_packet) << 16);
    endpoint[2] = uint32_t(ep0_ring) | 1; // Initial dequeue cycle = 1.
    endpoint[3] = ep0_ring >> 32;
    endpoint[4] = 8; // Average TRB length: setup packet.
    return true;
}
}
