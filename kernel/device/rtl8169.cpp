// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_provider.hpp>
#include <kernel/nic_info.hpp>
#include <kernel/dmar_handoff.hpp>
#include <kernel/rtl8169_policy.hpp>
#include <kernel/drivers/rtl8169.hpp>

namespace kernel::device {
namespace {
using namespace tunix::rtl8169;

volatile uint8_t* bytes(volatile uint32_t* r) {
    return reinterpret_cast<volatile uint8_t*>(r);
}

volatile uint16_t& word(volatile uint32_t* r, unsigned offset) {
    return *reinterpret_cast<volatile uint16_t*>(bytes(r) + offset);
}

constexpr uint16_t interrupts = 0x803f; // RX/TX completion/error, link, system error.

void mask(volatile uint32_t* r) {
    word(r, 0x3c) = 0;
    const uint16_t posted = word(r, 0x3c);
    (void)posted;
}

void arm(volatile uint32_t* r) {
    word(r, 0x3c) = interrupts;
}

void ack(volatile uint32_t* r) {
    word(r, 0x3e) = word(r, 0x3e);
}

bool pending(volatile uint32_t* r) {
    // The recheck itself substitutes for a hardware IRQ. Consume its latched
    // W1C causes before publishing the scan hint, including while IMR is zero.
    const auto cause = word(r, 0x3e) & interrupts;
    if (cause)
        word(r, 0x3e) = uint16_t(cause);
    return cause != 0;
}

bool quiescent(volatile uint32_t* r) {
    return supported_xid(r[0x40 / 4]) && !(bytes(r)[0x37] & 0x1c) && !word(r, 0x3c);
}

bool readback(volatile uint32_t* r) {
    asm volatile("mfence" ::: "memory");
    return supported_xid(r[0x40 / 4]);
}

bool drain(volatile uint32_t* r) {
    ControllerStop result;
    return rtl8169::stop(rtl8169::mmio(r), result);
}

bool sanitize(volatile uint32_t* r, uint64_t, const QueueGeometry&) {
    // Userspace initializes PHY and queues through its whole-controller grant.
    // Reset here withdraws state left by a preceding instance before reuse.
    return drain(r) && quiescent(r);
}

bool start(volatile uint32_t* r, uint64_t, const QueueGeometry&) {
    if (!supported_xid(r[0x40 / 4]) || r[0xe4 / 4] != iova + rx_ring || r[0xe8 / 4] ||
        r[0x20 / 4] != iova + tx_ring || r[0x24 / 4])
        return false;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    bytes(r)[0x37] = 0x0c;
    return (bytes(r)[0x37] & 0x1c) == 0x0c;
}

uint64_t identity(volatile uint32_t* r) {
    if (!supported_xid(r[0x40 / 4]))
        return 0;
    uint64_t mac = 0;
    for (unsigned n = 0; n < 6; ++n)
        mac |= uint64_t(bytes(r)[n]) << (8 * n);
    return !mac || mac == 0xffffffffffffull || (mac & 1) ? 0 : mac;
}

const Provider provider{.driver_class = DriverClass::ethernet,
                        .driver_path = "/usr/libexec/drivers/rtl8169-drv",
                        .policy = &nic::rtl8169_policy,
                        .register_bytes = 4096,
                        .kernel_pages = 1,
                        .quiescent = quiescent,
                        .readback = readback,
                        .drain = drain,
                        .sanitize = sanitize,
                        .mask = mask,
                        .arm = arm,
                        .ack = ack,
                        .pending = pending,
                        .clear = ack,
                        .start_io = start,
                        .nic_info = nic::single_queue<identity>,
                        .register_bar = 2,
                        .register_wide = true,
                        .retained_firmware = iommu::dmar::retained_nic,
                        .latched_irq = true,
                        .driver_controls_msix = true,
                        .enable_upstream = iommu::dmar::enable_nic_upstream};
}

const Provider& rtl8169_provider() {
    return provider;
}
}
