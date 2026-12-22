// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "intel_clock.hpp"
#include "intel_watermark.hpp"
#include <kernel/virtual_memory.hpp>

namespace kernel::device::intel_display {
struct InheritedPlane;

/** Gen13 combo HDMI/DVI backend. One exclusively owned linear plane on an
 * already powered pipe. The saved firmware state remains a retirement target. */
class ComboTmds {
    struct Scaler {
        uint32_t control{}, position{}, extent{};
    };

    struct State {
        ComboDpll pll;
        PlaneWatermarks wm;
        uint32_t timing[7]{};
        uint32_t source{}, context{}, func{}, conf{}, stride{}, size{};
        uint32_t dip{}, avi[8]{};
        Scaler scaler[2]{};
        uint32_t cursor{}, cursor_base{};
        uint32_t surface{};
    };

    volatile uint32_t* pipe_regs_{};
    memory::DeviceMapping core_{}, pll_{};
    unsigned pipe_{}, ddi_{}, pll_index_{}, crystal_{};
    uint32_t plane_control_{}, port_control_{}, initial_clock_{}, link_limit_{}, cdclk_{}, ddb_{};
    unsigned ddb_blocks_{};
    bool ipc_{}, ready_{}, modified_{};
    DisplayLatency latency_;
    State firmware_, current_;

    volatile uint32_t& pipe_reg(unsigned) const;
    volatile uint32_t& core_reg(unsigned) const;
    volatile uint32_t& scaler_reg(unsigned, unsigned) const;
    volatile uint32_t& pll_reg(unsigned) const;
    bool attached(const State&) const;
    bool program(const State&, const State&);
    bool recover(const State&);
    bool disable_pipe(const State&);
    bool enable_pipe(const State&);
    bool port_clock(const ComboDpll&);
    bool request_latency(uint64_t bar);
    State read_state() const;
    unsigned live_surface() const;

public:
    enum class Switch { confirmed, refused, uncertain };

    void discover(const InheritedPlane&, volatile uint32_t* pipe_regs, uint64_t bar,
                  unsigned max_tmds);
    unsigned refresh_mhz() const;
    bool firmware_timing(tunix_intel_mode&) const;

    bool modified() const {
        return modified_;
    }

    /** Return the required linear stride for a validated timing. */
    bool check(tunix_intel_mode&) const;

    /** Accept already bound, flushed pixels and keep the old image reachable
     * until the new plane has latched. A failed rollback returns uncertain. */
    Switch activate(const tunix_intel_mode&, uint32_t old_surface, uint32_t new_surface);
    Switch activate_firmware(uint32_t old_surface, uint32_t new_surface);

    /** Restore the original GOP state, including timing and pixel address. */
    bool restore(uint32_t old_surface);
};

}
