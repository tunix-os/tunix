// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/drivers/rtl8169.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>

namespace kernel::device::rtl8169 {
Io mmio(volatile void* base) {
    return {const_cast<void*>(base),
            [](void* p, unsigned offset, unsigned width, uint32_t& value) {
                if (!p || (width != 1 && width != 2 && width != 4) || offset % width ||
                    offset > 4096 - width)
                    return false;
                const auto address = reinterpret_cast<uintptr_t>(p) + offset;
                if (width == 1)
                    value = *reinterpret_cast<volatile uint8_t*>(address);
                else if (width == 2)
                    value = *reinterpret_cast<volatile uint16_t*>(address);
                else
                    value = *reinterpret_cast<volatile uint32_t*>(address);
                return true;
            },
            [](void* p, unsigned offset, unsigned width, uint32_t value) {
                if (!p || (width != 1 && width != 2 && width != 4) || offset % width ||
                    offset > 4096 - width)
                    return false;
                const auto address = reinterpret_cast<uintptr_t>(p) + offset;
                if (width == 1)
                    *reinterpret_cast<volatile uint8_t*>(address) = uint8_t(value);
                else if (width == 2)
                    *reinterpret_cast<volatile uint16_t*>(address) = uint16_t(value);
                else
                    *reinterpret_cast<volatile uint32_t*>(address) = value;
                return true;
            },
            [](void*) { return clock::now(); },
            [](void*) { thread::sleep_until(clock::now() + 100000); }};
}
}
