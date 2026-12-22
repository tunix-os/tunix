// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_transport.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::pci {
namespace {
SpinLock selector_lock;
}

void out32(uint16_t port, uint32_t value) {
    asm volatile("outl %0,%1" : : "a"(value), "Nd"(port) : "memory");
}

bool legacy_available() {
    // x86 configuration mechanism #1 selector probe; never write config data.
    LockedIrq guard(selector_lock);
    const uint32_t saved = x86::in32(0xcf8);
    out32(0xcf8, 0x80000000);
    const bool enabled = x86::in32(0xcf8) == 0x80000000;
    out32(0xcf8, 0);
    const bool disabled = x86::in32(0xcf8) == 0;
    out32(0xcf8, saved);
    return enabled && disabled;
}

bool legacy_read(void*, Address a, uint16_t offset, unsigned width, uint32_t& value) {
    if (a.segment || !valid_access(a, offset, width, 256)) {
        return false;
    }
    // CF8 is a selector, not device configuration. No CFC writes occur.
    // Preserve it and serialize the entire selector/data transaction.
    LockedIrq guard(selector_lock);
    const uint32_t saved = x86::in32(0xcf8);
    out32(0xcf8, 0x80000000u | (uint32_t(a.bus) << 16) | (uint32_t(a.device) << 11) |
                     (uint32_t(a.function) << 8) | (offset & ~3u));
    const uint16_t port = 0xcfc + (offset & 3);
    if (width == 1) {
        value = x86::in8(port);
    } else if (width == 2) {
        uint16_t v;
        asm volatile("inw %1,%0" : "=a"(v) : "Nd"(port) : "memory");
        value = v;
    } else {
        value = x86::in32(port);
    }
    out32(0xcf8, saved);
    return true;
}

bool legacy_firmware_write(Address a, uint16_t offset, unsigned width, uint32_t value) {
    if (a.segment || offset < 0x40 || !valid_access(a, offset, width, 256)) {
        return false;
    }
    // Same selector lock as inventory reads. Basic configuration headers stay
    // under the device ownership path, including command/BAR/bridge registers.
    LockedIrq guard(selector_lock);
    const uint32_t saved = x86::in32(0xcf8);
    out32(0xcf8, 0x80000000u | (uint32_t(a.bus) << 16) | (uint32_t(a.device) << 11) |
                     (uint32_t(a.function) << 8) | (offset & ~3u));
    const uint16_t port = 0xcfc + (offset & 3);
    if (width == 1) {
        x86::out8(port, value);
    } else if (width == 2) {
        asm volatile("outw %0,%1" : : "a"(uint16_t(value)), "Nd"(port) : "memory");
    } else {
        out32(port, value);
    }
    out32(0xcf8, saved);
    return true;
}

}
