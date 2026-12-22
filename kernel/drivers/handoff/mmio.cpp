// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/clock.hpp>
#include <kernel/drivers/handoff.hpp>
#include <kernel/thread.hpp>

namespace kernel::device {
ControllerControl mapped_controller(void* base, uint32_t bytes) {
    return {{base, bytes,
             [](void* p, uint32_t offset, uint32_t& value) {
                 value = *reinterpret_cast<volatile uint32_t*>(uintptr_t(p) + offset);
                 return true;
             }},
            [](void* p, uint32_t offset, uint32_t value) {
                *reinterpret_cast<volatile uint32_t*>(uintptr_t(p) + offset) = value;
                return true;
            },
            [](void*) { return clock::now(); },
            [](void*) { thread::sleep_until(clock::now() + 100000); }};
}
}
