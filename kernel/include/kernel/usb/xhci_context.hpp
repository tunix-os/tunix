#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::usb::xhci {
struct DeviceRoute {
    uint32_t route = 0; // Five 4-bit downstream hub-port numbers, nearest first.
    uint8_t root_port = 0, speed_id = 0;
    uint8_t tt_slot = 0, tt_port = 0;
};

// Construct a fresh Address Device input context. Output uses the controller's
// 32/64-byte context stride; reserved words remain zero. Buffer is CPU memory,
// not a hardware-owned output context. Publication and DMA registration belong
// to the adapter. No partially built context is submitted on failure.
bool address_context(void* buffer, size_t bytes, bool wide, DeviceRoute, uint64_t ep0_ring,
                     uint16_t max_packet);
}
