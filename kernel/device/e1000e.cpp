// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_provider.hpp>
#include <kernel/nic_info.hpp>
#include <kernel/nic_policy.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>

namespace kernel::device {
namespace {
// Intel 82574 datasheet 317694: sections 3.1.3.10, 4.6 and 10.2.
// Only the emulator handoff provider is qualified; physical firmware/PHY and
// sideband-management ownership are deliberately not inferred from this ID.
constexpr unsigned ctrl = 0, status = 8 / 4, rctl = 0x100 / 4, tctl = 0x400 / 4;
constexpr unsigned icr = 0xc0 / 4, ims = 0xd0 / 4, imc = 0xd8 / 4;
constexpr uint32_t interrupts = 1 | (1u << 2) | (1u << 4) | (1u << 6) | (1u << 7);

void mask(volatile uint32_t* r) {
    r[imc] = ~0u;
    (void)r[status];
}

void arm(volatile uint32_t* r) {
    r[ims] = interrupts;
}

void ack(volatile uint32_t* r) {
    (void)r[icr];
}

bool pending(volatile uint32_t* r) {
    return (r[icr] & interrupts) != 0;
}

bool quiescent(volatile uint32_t* r) {
    return r[status] != UINT32_MAX && !(r[rctl] & 2) && !(r[tctl] & 2) && !(r[ctrl] & (1u << 26));
}

bool readback(volatile uint32_t* r) {
    asm volatile("mfence" ::: "memory");
    const auto value = r[status];
    asm volatile("mfence" ::: "memory");
    return value != UINT32_MAX;
}

bool drain(volatile uint32_t* r) {
    mask(r);
    r[rctl] = r[rctl] & (~2u);
    r[tctl] = r[tctl] & (~2u);
    (void)r[status];
    r[ctrl] = r[ctrl] | (4); // GIO master-disable handshake, before clearing PCI BME.
    const auto deadline = clock::now() + 2000000000;
    do {
        const auto value = r[status];
        if (value != UINT32_MAX && !(value & (1u << 19)) && quiescent(r)) {
            return true;
        }
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}

bool sanitize(volatile uint32_t* r, uint64_t, const QueueGeometry&) {
    if (!drain(r)) {
        return false;
    }
    r[ctrl] = r[ctrl] | (1u << 26);
    const auto deadline = clock::now() + 100000000;
    do {
        if (!(r[ctrl] & (1u << 26))) {
            // Allow reset/NVM autoload to finish before programming control.
            thread::sleep_until(clock::now() + 20000000);
            mask(r);
            ack(r);
            r[ctrl] = (r[ctrl] & ~(4u | (1u << 11) | (1u << 12))) | (1u << 6);
            r[0x5b00 / 4] =
                r[0x5b00 / 4] | (1u << 22); // GCR requirement from initialization sequence.
            r[0x30 / 4] = 0;
            r[0x28 / 4] = 0;
            r[0x2c / 4] = 0; // No flow-control frames.
            // Receive multicast for IPv6 ND/DHCP/MLD. Membership and destination
            // policy remain in network-srv; this does not enable unicast promiscuity.
            r[rctl] = (1u << 4) | (1u << 15) | (1u << 26);   // MPE, BAM, strip FCS; RX disabled.
            r[tctl] = (1u << 3) | (0xfu << 4) | (63u << 12); // Padding, disabled.
            r[0x410 / 4] = 8 | (2u << 10) | (10u << 20);
            return quiescent(r);
        }
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}

bool start_io(volatile uint32_t* r, uint64_t, const QueueGeometry&) {
    r[rctl] = r[rctl] | (2);
    r[tctl] = r[tctl] | (2);
    (void)r[status];
    return (r[rctl] & 2) && (r[tctl] & 2);
}

uint64_t identity(volatile uint32_t* r) {
    return uint64_t(r[0x5400 / 4]) | (uint64_t(r[0x5404 / 4] & 0xffff) << 32);
}

bool emulator_bars(void*, const pci::Function& f, pci::Bar* bars, size_t& count) {
    // Complete e1000e model extents, not a physical-firmware handoff claim.
    constexpr uint64_t sizes[]{128 * 1024, 128 * 1024, 32, 16 * 1024};
    for (unsigned i = 0; i < 4; ++i) {
        const bool port = i == 2;
        const auto base = uint64_t(f.bars[i] & (port ? ~3u : ~15u));
        if (!base || bool(f.bars[i] & 1) != port || (!port && (f.bars[i] & 15))) {
            return false;
        }
        bars[i] = {{base, base + sizes[i]}, uint8_t(i), port, false, false};
    }
    if (f.bars[4] || f.bars[5]) {
        return false;
    }
    count = 4;
    return true;
}

const Provider provider{.driver_class = DriverClass::ethernet,
                        .driver_path = "/usr/libexec/drivers/e1000e-drv",
                        .policy = &nic::policy,
                        .register_bytes = 128u * 1024,
                        .kernel_pages = 32,
                        .quiescent = quiescent,
                        .readback = readback,
                        .drain = drain,
                        .sanitize = sanitize,
                        .mask = mask,
                        .arm = arm,
                        .ack = ack,
                        .pending = pending,
                        .clear = ack,
                        .start_io = start_io,
                        .nic_info = nic::single_queue<identity>,
                        .emulator_bars = emulator_bars};
}

const Provider& e1000e_provider() {
    return provider;
}
}
