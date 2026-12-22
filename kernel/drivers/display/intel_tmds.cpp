// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "intel_tmds.hpp"
#include "intel_plane.hpp"

#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>

namespace kernel::device::intel_display {
namespace {

// Display register layout and transition order from Linux v6.12 i915
// intel_display.c, intel_ddi.c, intel_dpll_mgr.c and skl_watermark.c.
constexpr unsigned core_page = 0x45000, pll_page = 0x164000, pcode_page = 0x138000;
constexpr unsigned timing_regs[]{0x60000, 0x60004, 0x60008, 0x6000c, 0x60010, 0x60014, 0x60028};
constexpr unsigned source_reg = 0x6001c, context_reg = 0x6007c;
constexpr unsigned dip_ctl = 0x60200, avi_data = 0x60220, func_reg = 0x60400;
constexpr unsigned conf_reg = 0x70008, misc_reg = 0x70030, frame_reg = 0x70040;
constexpr unsigned cursor_ctl = 0x70080, cursor_base = 0x70084;
constexpr unsigned scaler_ctl = 0x68180, scaler_position = 0x68170, scaler_extent = 0x68174;
constexpr unsigned primary_ctl = 0x70180, primary_stride = 0x70188, primary_size = 0x70190;
constexpr unsigned primary_surface = 0x7019c, primary_live = 0x701ac;
constexpr unsigned primary_wm = 0x70240, primary_sagv = 0x70258, primary_sagv_trans = 0x7025c;
constexpr unsigned primary_transition = 0x70268, primary_ddb = 0x7027c;
constexpr unsigned ddi_buf = 0x64000, trans_clk_sel = 0x46140, wm_linetime = 0x45270;
constexpr unsigned clock_select = 0x164280, cdclk_reg = 0x46000, pll_base = 0x46010;
constexpr unsigned dc_state_reg = 0x45504;
constexpr uint32_t dc_enable_mask = (1u << 30) | 0xb;
constexpr uint32_t enable = 1u << 31, state_enabled = 1u << 30, ddi_idle = 1u << 7;
constexpr uint32_t pll_power = 1u << 27, pll_powered = 1u << 26, avi_enable = 1u << 12;
constexpr uint32_t address_mask = 0xfffff000u;

bool await(volatile uint32_t& reg, uint32_t mask, uint32_t value, uint64_t us) {
    const auto deadline = clock::now() + us * 1000;
    do {
        if ((reg & mask) == value)
            return true;
        if (us <= 200)
            asm volatile("pause");
        else
            thread::sleep_until(clock::now() + 100000);
    } while (clock::now() < deadline);
    return false;
}

bool vblank(volatile uint32_t& frame) {
    const auto previous = frame;
    const auto deadline = clock::now() + 250000000;
    do {
        if (frame != previous)
            return true;
        thread::sleep_until(clock::now() + 1000000);
    } while (clock::now() < deadline);
    return false;
}

constexpr uint32_t pair(unsigned start, unsigned end) {
    return (start - 1) | ((end - 1) << 16);
}

bool same_pll(ComboDpll a, ComboDpll b) {
    return a.cfgcr0 == b.cfgcr0 && a.cfgcr1 == b.cfgcr1;
}

// HDMI AVI v2 packet, full-range RGB with no pixel repetition. The GPU
// inserts ECC at byte 3; leave that byte empty and checksum the packet itself.
void avi(uint32_t (&words)[8]) {
    uint8_t bytes[32]{0x82, 0x02, 13};
    bytes[7] = 2u << 2; // RGB Quantization Range: full.
    for (const auto byte : bytes)
        bytes[4] -= byte;
    for (unsigned i = 0; i < 8; ++i)
        words[i] = uint32_t(bytes[4 * i]) | uint32_t(bytes[4 * i + 1]) << 8 |
                   uint32_t(bytes[4 * i + 2]) << 16 | uint32_t(bytes[4 * i + 3]) << 24;
}

}

volatile uint32_t& ComboTmds::pipe_reg(unsigned address) const {
    return pipe_regs_[(address + pipe_ * 0x1000 - InheritedPlane::register_begin) / 4];
}

volatile uint32_t& ComboTmds::core_reg(unsigned address) const {
    return static_cast<volatile uint32_t*>(core_.base)[(address - core_page) / 4];
}

volatile uint32_t& ComboTmds::scaler_reg(unsigned address, unsigned index) const {
    return pipe_regs_[(address + pipe_ * 0x800 + index * 0x100 - InheritedPlane::register_begin) /
                      4];
}

volatile uint32_t& ComboTmds::pll_reg(unsigned address) const {
    return static_cast<volatile uint32_t*>(pll_.base)[(address - pll_page) / 4];
}

bool ComboTmds::request_latency(uint64_t bar) {
    auto map = memory::map_device({bar + pcode_page}, 1);
    if (!map.base)
        return false;
    auto* regs = static_cast<volatile uint32_t*>(map.base);
    const auto request = [regs](unsigned command, uint32_t& val) {
        auto& mailbox = regs[0x124 / 4];
        if (mailbox & enable)
            return false;
        regs[0x128 / 4] = val;
        regs[0x12c / 4] = 0;
        mailbox = enable | command;
        if (!await(mailbox, enable, 0, 500) || (mailbox & 255))
            return false;
        val = regs[0x128 / 4];
        return true;
    };
    uint32_t first = 0, second = 1, sagv = 0;
    const bool ok = request(6, first) && request(6, second) && request(0x23, sagv);
    if (!memory::unmap_device(map))
        debug::panic("intel-display", "could not release PCODE mailbox");
    if (!ok || sagv > UINT16_MAX)
        return false;
    bool valid = true;
    for (unsigned i = 0; i < watermark_levels; ++i) {
        const auto us = ((i < 4 ? first : second) >> (8 * (i % 4))) & 255u;
        if (i && !us)
            valid = false;
        if (valid)
            latency_.level[i] = us + ((first & 255u) ? 0 : 3);
    }
    // i915 applies the 16-GiB DIMM read-latency workaround when DIMM data
    // cannot be confidently classified.
    ++latency_.level[0];
    latency_.sagv = sagv;
    return true;
}

ComboTmds::State ComboTmds::read_state() const {
    State image{};
    const auto cfg = clock_select + 4 + pll_index_ * 8;
    image.pll = {pll_reg(cfg), pll_reg(cfg + 4)};
    for (unsigned i = 0; i < sizeof(timing_regs) / sizeof(*timing_regs); ++i)
        image.timing[i] = pipe_reg(timing_regs[i]);
    image.source = pipe_reg(source_reg);
    image.context = pipe_reg(context_reg);
    image.func = pipe_reg(func_reg);
    image.conf = pipe_reg(conf_reg) & ~state_enabled;
    image.stride = pipe_reg(primary_stride);
    image.size = pipe_reg(primary_size);
    image.surface = pipe_reg(primary_surface);
    image.dip = pipe_reg(dip_ctl);
    image.cursor = pipe_reg(cursor_ctl);
    image.cursor_base = pipe_reg(cursor_base);
    for (unsigned i = 0; i < sizeof(image.scaler) / sizeof(*image.scaler); ++i)
        image.scaler[i] = {scaler_reg(scaler_ctl, i), scaler_reg(scaler_position, i),
                           scaler_reg(scaler_extent, i)};
    for (unsigned i = 0; i < 8; ++i)
        image.avi[i] = pipe_reg(avi_data + i * 4);
    for (unsigned i = 0; i < watermark_levels; ++i)
        image.wm.level[i] = pipe_reg(primary_wm + i * 4);
    image.wm.trans = pipe_reg(primary_transition);
    image.wm.sagv = pipe_reg(primary_sagv);
    image.wm.sagv_trans = pipe_reg(primary_sagv_trans);
    image.wm.line_time = core_reg(wm_linetime + pipe_ * 4);
    return image;
}

unsigned ComboTmds::live_surface() const {
    return pipe_reg(primary_live) & address_mask;
}

void ComboTmds::discover(const InheritedPlane& plane, volatile uint32_t* regs, uint64_t bar,
                         unsigned max_tmds) {
    const auto ddi = plane.tmds_ddi(regs);
    if (ddi == UINT32_MAX)
        return;
    pipe_ = plane.pipe;
    ddi_ = ddi;
    pipe_regs_ = regs;
    crystal_ = crystal_khz(regs[1]); // SKL_DSSM, following SKL_DFSM.
    const auto fused = regs[0];      // SKL_DFSM
    const auto other_pipe = [regs, fused, this](unsigned index) {
        constexpr uint32_t disabled[]{1u << 30, 1u << 21, 1u << 28};
        return index != pipe_ && !(fused & disabled[index]) &&
               (regs[(conf_reg + index * 0x1000 - InheritedPlane::register_begin) / 4] &
                (enable | state_enabled));
    };
    if (!crystal_ || other_pipe(0) || other_pipe(1) || other_pipe(2) ||
        (pipe_reg(misc_reg) & ((1u << 27) | (1u << 11))) || pipe_reg(0x6002c) ||
        (pipe_reg(conf_reg) & (7u << 21))) {
        KLOG(info, "intel-display",
             "modeset unavailable: pipe sharing, reference clock or pixel format");
        return;
    }
    const auto func = pipe_reg(func_reg);
    // Reject active link features which this RGB TMDS backend doesn't own.
    if ((func & ((7u << 20) | (1u << 9) | (1u << 7) | (1u << 6) | (1u << 4) | 1u)) ||
        pipe_reg(0x60404)) {
        KLOG(info, "intel-display", "modeset unavailable: DDI function=%x function2=%x",
             uint64_t(func), uint64_t(pipe_reg(0x60404)));
        return;
    }
    // i915 exposes four sprites alongside the primary plane on display 13.
    // Keep native modesetting disabled while the firmware uses another sprite.
    for (unsigned index = 1; index <= 4; ++index)
        if (pipe_reg(primary_ctl + index * 0x100) & enable) {
            KLOG(info, "intel-display", "modeset unavailable: inherited plane=%u active",
                 uint64_t(index + 1));
            return;
        }
    core_ = memory::map_device({bar + core_page}, 2);
    pll_ = memory::map_device({bar + pll_page}, 1);
    if (!core_.base || !pll_.base)
        return;
    const auto mux = pll_reg(clock_select);
    pll_index_ = (mux >> (2 * ddi)) & 3;
    if (pll_index_ >= 2 || mux & (1u << (10 + ddi)))
        return;
    // Keep all power wells on and require firmware's display deep idle to
    // be disabled until the DMC/clock-domain ownership path is available.
    const auto pll_state = core_reg(pll_base + pll_index_ * 4);
    constexpr auto running = enable | state_enabled | pll_power | pll_powered;
    const auto other = ddi ^ 1;
    const auto other_pll = (mux >> (2 * other)) & 3;
    const auto other_clocked = !(mux & (1u << (10 + other)));
    if ((pll_state & running) != running || (core_reg(dc_state_reg) & dc_enable_mask) ||
        (other_clocked && other_pll == pll_index_) ||
        core_reg(trans_clk_sel + pipe_ * 4) != ((ddi + 1) << 28)) {
        KLOG(info, "intel-display", "modeset unavailable: pll=%x mux=%x DC=%x transclock=%x",
             uint64_t(pll_state), uint64_t(mux), uint64_t(core_reg(dc_state_reg)),
             uint64_t(core_reg(trans_clk_sel + pipe_ * 4)));
        return;
    }
    port_control_ = regs[(ddi_buf + ddi * 0x100 - InheritedPlane::register_begin) / 4] & ~ddi_idle;
    if (!(port_control_ & enable))
        return;

    firmware_ = read_state();
    current_ = firmware_;
    initial_clock_ = tmds_clock_khz(firmware_.pll, crystal_);
    // Staying below the scrambling threshold avoids changing link SCDC
    // state. Use the narrower DVI limit and firmware transmitter limit.
    link_limit_ = ((firmware_.func >> 24) & 7) == 1 ? 165000 : 340000;
    if (max_tmds && max_tmds < link_limit_)
        link_limit_ = max_tmds;
    ddb_ = pipe_reg(primary_ddb);
    const auto begin = ddb_ & 4095, end = (ddb_ >> 16) & 4095;
    if (end >= begin)
        ddb_blocks_ = end + 1 - begin;
    // CDCLK_CTL encodes (frequency in MHz - 1) in half-MHz units.
    cdclk_ = ((core_reg(cdclk_reg) & 0x7ff) + 2) * 500;
    ipc_ = core_reg(0x45004) & (1u << 3);
    plane_control_ = plane.control;
    if (!initial_clock_ || initial_clock_ > 340000 || cdclk_ < initial_clock_ ||
        firmware_.surface != plane.surface || (firmware_.timing[0] & 65535) + 1 != plane.width ||
        (firmware_.timing[3] & 65535) + 1 != plane.height) {
        KLOG(info, "intel-display",
             "modeset unavailable: clock=%u CDCLK=%u HTOTAL=%x VTOTAL=%x plane=%x",
             uint64_t(initial_clock_), uint64_t(cdclk_), uint64_t(firmware_.timing[0]),
             uint64_t(firmware_.timing[3]), uint64_t(firmware_.surface));
        return;
    }
    if (!request_latency(bar)) {
        KLOG(info, "intel-display", "modeset unavailable: PCODE display latencies unavailable");
        return;
    }
    ready_ = true;
    KLOG(info, "intel-display",
         "TMDS pipe=%u DDI=%u PLL=%u clock=%u CDCLK=%u DDB=%u latency=%u SAGV=%u", uint64_t(pipe_),
         uint64_t(ddi_), uint64_t(pll_index_), uint64_t(initial_clock_), uint64_t(cdclk_),
         uint64_t(ddb_blocks_), uint64_t(latency_.level[0]), uint64_t(latency_.sagv));
}

unsigned ComboTmds::refresh_mhz() const {
    const auto total =
        uint64_t((firmware_.timing[0] >> 16) + 1) * ((firmware_.timing[3] >> 16) + 1);
    return (uint64_t(initial_clock_) * 1000000 + total / 2) / total;
}

bool ComboTmds::firmware_timing(tunix_intel_mode& mode) const {
    if (!initial_clock_)
        return false;
    const auto start = [](uint32_t packed) { return (packed & 0xffffu) + 1; };
    const auto end = [](uint32_t packed) { return (packed >> 16) + 1; };
    mode.flags = (firmware_.func >> 16) & 3;
    mode.clock_khz = initial_clock_;
    mode.pitch = (firmware_.stride & 0xfffu) * 64;
    mode.width = start(firmware_.timing[0]);
    mode.htotal = end(firmware_.timing[0]);
    mode.hsync_start = start(firmware_.timing[2]);
    mode.hsync_end = end(firmware_.timing[2]);
    mode.height = start(firmware_.timing[3]);
    mode.vtotal = end(firmware_.timing[3]);
    mode.vsync_start = start(firmware_.timing[5]);
    mode.vsync_end = end(firmware_.timing[5]);
    return true;
}

bool ComboTmds::check(tunix_intel_mode& t) const {
    if (!ready_ || t.flags & ~(TU_INTEL_MODE_PHSYNC | TU_INTEL_MODE_PVSYNC) ||
        t.clock_khz < 25000 || t.clock_khz > cdclk_ || t.clock_khz > link_limit_ || t.width < 64 ||
        t.width > 5120 || !t.height || t.height > 4320 || t.hsync_start <= t.width ||
        t.hsync_end <= t.hsync_start || t.htotal < t.hsync_end || t.vsync_start < t.height ||
        t.vsync_end <= t.vsync_start || t.vtotal < t.vsync_end || t.htotal > 16384 ||
        t.vtotal > 8192 || t.htotal - t.width < 32 || t.vtotal - t.height < 5)
        return false;
    ComboDpll clock;
    PlaneWatermarks wm;
    if (!plan_combo_dpll(t.clock_khz, crystal_, clock) ||
        !plan_watermarks(t, latency_, ddb_blocks_, ipc_, wm))
        return false;
    t.pitch = (t.width * 4 + 63) & ~63u;
    return true;
}

bool ComboTmds::disable_pipe(const State& old) {
    // Cursor base arms the disabled cursor at vblank. Preserve its firmware
    // binding for restoration and do not install a userspace cursor here.
    pipe_reg(cursor_ctl) = old.cursor & ~0x27u;
    pipe_reg(cursor_base) = old.cursor_base;
    pipe_reg(primary_ctl) = plane_control_ & ~enable;
    pipe_reg(primary_surface) = old.surface;
    if ((pipe_reg(conf_reg) & state_enabled) && !vblank(pipe_reg(frame_reg)))
        return false;

    pipe_reg(conf_reg) = old.conf & ~enable;
    if (!await(pipe_reg(conf_reg), state_enabled, 0, 100000))
        return false;
    pipe_reg(func_reg) = 0;
    for (unsigned i = 0; i < sizeof(old.scaler) / sizeof(*old.scaler); ++i) {
        scaler_reg(scaler_ctl, i) = 0;
        scaler_reg(scaler_position, i) = 0;
        scaler_reg(scaler_extent, i) = 0;
    }
    pipe_reg(dip_ctl) = 0;
    auto& port = pipe_regs_[(ddi_buf + ddi_ * 0x100 - InheritedPlane::register_begin) / 4];
    port = port_control_ & ~enable;
    if (!await(port, ddi_idle, ddi_idle, 1000))
        return false;
    core_reg(trans_clk_sel + pipe_ * 4) = 0;
    return true;
}

bool ComboTmds::port_clock(const ComboDpll& target) {
    auto& mux = pll_reg(clock_select);
    auto& control = core_reg(pll_base + pll_index_ * 4);
    const auto cfg = clock_select + 4 + pll_index_ * 8;
    const auto off = 1u << (10 + ddi_);
    mux = mux | off;
    uint32_t ctl = control & ~(state_enabled | pll_powered);
    control = ctl & ~enable;
    if (!await(control, state_enabled, 0, 200))
        return false;
    control = ctl & ~(enable | pll_power);
    if (!await(control, pll_powered, 0, 200))
        return false;
    control = (ctl & ~enable) | pll_power;
    if (!await(control, pll_powered, pll_powered, 200))
        return false;
    pll_reg(cfg) = target.cfgcr0;
    pll_reg(cfg + 4) = target.cfgcr1;
    if (pll_reg(cfg + 4) != target.cfgcr1)
        return false;
    control = ctl | pll_power | enable;
    if (!await(control, state_enabled, state_enabled, 200))
        return false;
    mux = mux & ~off;
    return true;
}

bool ComboTmds::enable_pipe(const State& next) {
    core_reg(trans_clk_sel + pipe_ * 4) = (ddi_ + 1) << 28;
    pipe_reg(func_reg) = next.func & ~enable;
    pipe_reg(context_reg) = next.context;
    for (unsigned i = 0; i < sizeof(timing_regs) / sizeof(*timing_regs); ++i)
        pipe_reg(timing_regs[i]) = next.timing[i];
    pipe_reg(source_reg) = next.source;
    for (unsigned i = 0; i < sizeof(next.scaler) / sizeof(*next.scaler); ++i) {
        scaler_reg(scaler_ctl, i) = next.scaler[i].control;
        scaler_reg(scaler_position, i) = next.scaler[i].position;
        scaler_reg(scaler_extent, i) = next.scaler[i].extent;
    }
    core_reg(wm_linetime + pipe_ * 4) = next.wm.line_time;
    for (unsigned i = 0; i < watermark_levels; ++i)
        pipe_reg(primary_wm + i * 4) = next.wm.level[i];
    pipe_reg(primary_transition) = next.wm.trans;
    pipe_reg(primary_sagv) = next.wm.sagv;
    pipe_reg(primary_sagv_trans) = next.wm.sagv_trans;
    for (unsigned i = 0; i < 8; ++i)
        pipe_reg(avi_data + i * 4) = next.avi[i];
    pipe_reg(dip_ctl) = next.dip;

    pipe_reg(func_reg) = next.func;
    pipe_reg(conf_reg) = next.conf;
    if (!await(pipe_reg(conf_reg), state_enabled, state_enabled, 100000))
        return false;
    auto& port = pipe_regs_[(ddi_buf + ddi_ * 0x100 - InheritedPlane::register_begin) / 4];
    port = port_control_;
    if (!await(port, ddi_idle, 0, 1000))
        return false;

    pipe_reg(cursor_ctl) = next.cursor;
    pipe_reg(cursor_base) = next.cursor_base;
    pipe_reg(primary_stride) = next.stride;
    pipe_reg(primary_size) = next.size;
    pipe_reg(primary_ctl) = plane_control_;
    pipe_reg(primary_surface) = next.surface;
    return vblank(pipe_reg(frame_reg)) && vblank(pipe_reg(frame_reg)) &&
           live_surface() == next.surface;
}

bool ComboTmds::attached(const State& expected) const {
    const auto mux = pll_reg(clock_select);
    const auto other = ddi_ ^ 1;
    const auto other_pll = (mux >> (2 * other)) & 3;
    const auto other_off = mux & (1u << (10 + other));
    const auto cfg = clock_select + 4 + pll_index_ * 8;
    const auto pll_control = core_reg(pll_base + pll_index_ * 4);
    constexpr auto running = enable | state_enabled | pll_power | pll_powered;
    if ((pll_control & running) != running || (!other_off && other_pll == pll_index_) ||
        ((mux >> (2 * ddi_)) & 3) != pll_index_ || (mux & (1u << (10 + ddi_))) ||
        (core_reg(dc_state_reg) & dc_enable_mask) ||
        ((core_reg(cdclk_reg) & 0x7ff) + 2) * 500 != cdclk_ || pipe_reg(primary_ddb) != ddb_ ||
        core_reg(trans_clk_sel + pipe_ * 4) != ((ddi_ + 1) << 28) ||
        pipe_reg(func_reg) != expected.func ||
        pipe_reg(conf_reg) != (expected.conf | state_enabled) ||
        pipe_reg(primary_ctl) != plane_control_ || pipe_reg(primary_stride) != expected.stride ||
        pipe_reg(primary_size) != expected.size || pipe_reg(primary_surface) != expected.surface ||
        live_surface() != expected.surface ||
        !same_pll({pll_reg(cfg), pll_reg(cfg + 4)}, expected.pll))
        return false;
    for (unsigned i = 0; i < sizeof(timing_regs) / sizeof(*timing_regs); ++i)
        if (pipe_reg(timing_regs[i]) != expected.timing[i])
            return false;
    return true;
}

bool ComboTmds::program(const State& old, const State& next) {
    if (!disable_pipe(old)) {
        KLOG(warning, "intel-display", "TMDS pipe=%u did not quiesce conf=%x", uint64_t(pipe_),
             uint64_t(pipe_reg(conf_reg)));
        return false;
    }
    if (!same_pll(old.pll, next.pll) && !port_clock(next.pll)) {
        KLOG(warning, "intel-display", "TMDS PLL=%u did not lock state=%x", uint64_t(pll_index_),
             uint64_t(core_reg(pll_base + pll_index_ * 4)));
        return false;
    }
    if (!enable_pipe(next) || !attached(next)) {
        const auto port = pipe_regs_[(ddi_buf + ddi_ * 0x100 - InheritedPlane::register_begin) / 4];
        KLOG(warning, "intel-display",
             "TMDS pipe=%u did not latch conf=%x DDI=%x live=%x wanted=%x", uint64_t(pipe_),
             uint64_t(pipe_reg(conf_reg)), uint64_t(port), uint64_t(live_surface()),
             uint64_t(next.surface));
        return false;
    }
    return true;
}

bool ComboTmds::recover(const State& target) {
    // Reconstruct the old pipe only after proving the attempted pipe and
    // port have stopped. Reprogram the known PLL if its lock is uncertain.
    auto partial = read_state();
    partial.surface = live_surface();
    return disable_pipe(partial) && port_clock(target.pll) && enable_pipe(target) &&
           attached(target);
}

ComboTmds::Switch ComboTmds::activate(const tunix_intel_mode& mode, uint32_t old_surface,
                                      uint32_t new_surface) {
    auto validated = mode;
    if (new_surface & ~address_mask || !check(validated) || validated.pitch != mode.pitch)
        return Switch::refused;
    auto old = current_;
    old.surface = old_surface;
    if (!attached(old))
        return Switch::refused;
    State next = firmware_;
    if (!plan_combo_dpll(mode.clock_khz, crystal_, next.pll) ||
        !plan_watermarks(mode, latency_, ddb_blocks_, ipc_, next.wm))
        return Switch::refused;
    next.timing[0] = pair(mode.width, mode.htotal);
    next.timing[1] = pair(mode.width, mode.htotal);
    next.timing[2] = pair(mode.hsync_start, mode.hsync_end);
    next.timing[3] = pair(mode.height, mode.vtotal);
    next.timing[4] = pair(1, mode.vtotal); // Context latency replaces VBLANK_START on display 13.
    next.timing[5] = pair(mode.vsync_start, mode.vsync_end);
    next.timing[6] = 0;
    next.source = pair(mode.height, mode.width); // PIPESRC has height in its low half.
    next.context = 0;
    for (auto& scaler : next.scaler)
        scaler = {};
    next.cursor &= ~0x27u;
    next.func &= ~(3u << 16);
    next.func |= mode.flags << 16;
    next.surface = new_surface;
    next.stride = mode.pitch / 64;
    next.size = pair(mode.width, mode.height);
    if (((next.func >> 24) & 7) == 0) {
        next.dip = avi_enable;
        avi(next.avi);
    } else {
        next.dip = 0;
    }
    if (!program(old, next)) {
        const auto restored = recover(old);
        KLOG(warning, "intel-display",
             "timing %ux%u clock=%u refused; previous scanout restored=%u", uint64_t(mode.width),
             uint64_t(mode.height), uint64_t(mode.clock_khz), uint64_t(restored));
        return restored ? Switch::refused : Switch::uncertain;
    }
    current_ = next;
    modified_ = true;
    return Switch::confirmed;
}

ComboTmds::Switch ComboTmds::activate_firmware(uint32_t old_surface, uint32_t new_surface) {
    if (!modified_ || (new_surface & ~address_mask))
        return Switch::refused;
    auto old = current_;
    auto next = firmware_;
    old.surface = old_surface;
    if (!attached(old))
        return Switch::refused;
    next.surface = new_surface;
    if (!program(old, next))
        return recover(old) ? Switch::refused : Switch::uncertain;
    current_ = next;
    modified_ = false;
    return Switch::confirmed;
}

bool ComboTmds::restore(uint32_t old_surface) {
    return activate_firmware(old_surface, firmware_.surface) == Switch::confirmed;
}

}
