// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/memory.hpp>

namespace kernel::device::intel_display {
/// The already running linear primary plane. All register offsets are relative
/// to the device's verified GTTMMADR BAR. No power wells are enabled here.
struct InheritedPlane {
    static constexpr unsigned register_begin = 0x51000, register_end = 0x73000;
    unsigned pipe{}, control{};
    uint32_t surface{}, width{}, height{}, pitch{};

    bool discover(volatile uint32_t* registers, const memory::Framebuffer&, uint64_t aperture);
    unsigned tmds_ddi(const volatile uint32_t* registers) const;
    /// Read the hardware frame counter from this admitted pipe.
    uint32_t frame_number(const volatile uint32_t* registers) const;
    bool arm(volatile uint32_t* registers, uint32_t current, uint32_t next,
             void (*pending)(void*) = nullptr, void* context = nullptr,
             uint32_t* latch_frames = nullptr) const;
};
}
