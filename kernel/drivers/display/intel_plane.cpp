// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "intel_plane.hpp"
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>

namespace kernel::device::intel_display {
namespace {
// Linux v6.12 i915_reg.h and skl_universal_plane_regs.h (MIT).
// The i915 Alder Lake-N display descriptor enables pipe A through C before DFSM.
constexpr uint32_t pipe_disable[]{1u << 30, 1u << 21, 1u << 28};
constexpr uint32_t frame_count = 0x70040, transconf = 0x70008;
constexpr uint32_t plane_control = 0x70180, stride = 0x70188, position = 0x7018c;
constexpr uint32_t size = 0x70190, surface = 0x7019c, offset = 0x701a4, live = 0x701ac;
constexpr uint32_t color_control = 0x701cc;
constexpr uint32_t address_mask = 0xfffff000u;
constexpr uint32_t xrgb8888 = 4u << 24, enable = 1u << 31;
constexpr uint32_t unsupported =
    (3u << 21) | (1u << 20) | (1u << 15) | (7u << 10) | (3u << 8) | (1u << 4) | 3;
}

bool InheritedPlane::discover(volatile uint32_t* regs, const memory::Framebuffer& frame,
                              uint64_t aperture) {
    if (frame.bpp != 32 || frame.red_bits != 8 || frame.green_bits != 8 || frame.blue_bits != 8 ||
        frame.red_position != 16 || frame.green_position != 8 || frame.blue_position ||
        frame.pitch < uint64_t(frame.width) * 4 ||
        frame.bytes != uint64_t(frame.pitch) * frame.height || frame.address < aperture ||
        frame.address - aperture > address_mask || ((frame.address - aperture) & 4095))
        return false;
    const auto fused = regs[0]; // SKL_DFSM
    if (fused == UINT32_MAX)
        return false;
    InheritedPlane found;
    for (unsigned i = 0; i < sizeof(pipe_disable) / sizeof(*pipe_disable); ++i) {
        if (fused & pipe_disable[i])
            continue;
        const auto base = i * 0x1000;
        const auto read = [regs, base](unsigned reg) {
            return regs[(reg + base - register_begin) / 4];
        };
        if ((read(transconf) >> 30) != 3)
            continue;
        const auto ctl = read(plane_control);
        const auto src = read(size);
        const auto programmed = read(intel_display::surface);
        const auto current = read(live);
        const auto pitch_bytes = (read(stride) & 0xfff) * 64;
        KLOG(info, "intel-plane", "pipe=%u ctl=%x size=%x stride=%u surface=%x live=%x",
             uint64_t(i), uint64_t(ctl), uint64_t(src), uint64_t(pitch_bytes), uint64_t(programmed),
             uint64_t(current));
        if ((ctl & (enable | (31u << 23) | unsupported)) != (enable | xrgb8888) ||
            (read(color_control) & 0x30) || read(position) || read(offset) ||
            ((programmed | current) & ~address_mask) || programmed != current ||
            current != frame.address - aperture || pitch_bytes != frame.pitch ||
            (src & 0x1fff) + 1 != frame.width || ((src >> 16) & 0x1fff) + 1 != frame.height ||
            read(plane_control) != ctl || read(live) != current)
            continue;
        if (found.width)
            return false;
        found = {i, ctl, current, frame.width, frame.height, pitch_bytes};
    }
    if (!found.width)
        return false;
    *this = found;
    return true;
}

unsigned InheritedPlane::tmds_ddi(const volatile uint32_t* regs) const {
    // ADL-N combo PHY: the transcoder names the actual DDI, independently
    // of the pipe, firmware child order and any userspace connector number.
    if (!width)
        return UINT32_MAX;
    constexpr unsigned ddi_function = 0x60400;
    const auto ctl = regs[(ddi_function + pipe * 0x1000 - register_begin) / 4];
    const auto port = (ctl >> 27) & 15;
    if (!(ctl & enable) || ((ctl >> 24) & 7) > 1 || port < 1 || port > 2)
        return UINT32_MAX;
    return port - 1;
}

uint32_t InheritedPlane::frame_number(const volatile uint32_t* regs) const {
    return regs[(frame_count + pipe * 0x1000 - register_begin) / 4];
}

bool InheritedPlane::arm(volatile uint32_t* regs, uint32_t current, uint32_t next,
                         void (*pending)(void*), void* context, uint32_t* latch_frames) const {
    if (!width || (next & ~address_mask))
        return false;
    const auto read = [ regs, this ](unsigned reg)->volatile uint32_t& {
        return regs[(reg + pipe * 0x1000 - register_begin) / 4];
    };
    if (read(plane_control) != control || (read(intel_display::surface) & address_mask) != current)
        return false;
    // Ordinary flips change only the address. The active timing, stride
    // and control registers stay the same. PLANE_SURF arms at vblank.
    const auto submitted = latch_frames ? read(frame_count) : 0;
    read(intel_display::surface) = next;
    const uint32_t posted = read(intel_display::surface);
    (void)posted;
    if (pending && (read(live) & address_mask) != next) {
        pending(context);
#if TUNIX_INTEL_DISPLAY_RECOVERY_TEST == 1
        // Sample before logging. Serial output can take longer than the
        // remaining interval to vblank.
        const bool still_pending = (read(live) & address_mask) != next;
        KLOG(info, "intel-display", "fixture: SIGKILL posted, flip still pending=%u",
             uint64_t(still_pending));
#endif
    }
    const auto deadline = clock::now() + 250000000;
    while (clock::now() < deadline) {
        if ((read(live) & address_mask) == next) {
            const auto latched = read(frame_count);
            if (latch_frames)
                *latch_frames = latched - submitted;
            while (clock::now() < deadline) {
                if (read(frame_count) != latched)
                    return (read(live) & address_mask) == next;
                thread::sleep_until(clock::now() + 1000000);
            }
            return false;
        }
        thread::sleep_until(clock::now() + 1000000);
    }
    return false;
}
}
