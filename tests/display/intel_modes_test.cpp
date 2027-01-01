// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../../kernel/drivers/display/intel_clock.hpp"
#include "../../kernel/drivers/display/intel_ddc.hpp"
#include "../../kernel/drivers/display/intel_gmbus.hpp"
#include "../../kernel/drivers/display/intel_watermark.hpp"
#include "../../userspace/services/display/edid/timings.hpp"
#include "../../userspace/services/display/edid/identity.hpp"
#include "../../userspace/drivers/intel-gpu/connection.hpp"

#include <assert.h>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <vector>

using namespace kernel::device::intel_display;
using namespace tunix::display::edid;

void check_gmbus() {
    using namespace gmbus;
    enum class Link { alive, unplugged, hung };
    Link link = Link::alive;
    unsigned selector = 2, segment = 0, byte = 0, starts = 0, stops = 0, resets = 0;
    unsigned result_status = 0;
    const auto read = [&](unsigned reg) -> uint32_t {
        if (reg == bus_select)
            return selector;
        if (reg == status)
            return result_status;
        assert(reg == data);
        assert(byte < 1024);
        const auto first = byte;
        byte += 4;
        if (!(byte & 127))
            result_status = active | wait_phase;
        uint32_t word = 0;
        for (unsigned i = 0; i < 4; ++i)
            word |= ((first + i + segment) & 255u) << (8 * i);
        return word;
    };
    const auto write = [&](unsigned reg, uint32_t value) {
        if (reg == bus_select) {
            selector = value;
            return;
        }
        assert(selector == 1);
        if (reg == data) {
            segment = value;
            return;
        }
        assert(reg == command);
        if (value == clear_error) {
            assert(!(result_status & active));
            result_status = 0;
            ++resets;
        } else if (value == (ready | stop_cycle)) {
            assert(result_status == (active | wait_phase));
            assert(!(byte & 127));
            result_status = 0;
            ++stops;
        } else if (value & ready) {
            if (link == Link::unplugged)
                result_status = nak;
            else if (link == Link::hung)
                result_status = active;
            else if (((value >> 1) & 127) == 0x30) {
                assert(value == (ready | wait_cycle | (1u << 16) | (0x30u << 1)));
                result_status = active | wait_phase;
            } else {
                assert((value & ~(1u << 15)) ==
                       (ready | wait_cycle | index_cycle | (128u << 16) | (0x50u << 1) | 1u));
                byte = segment * 256 + ((value & (1u << 15)) ? 128u : 0u);
                result_status = active | data_ready;
                ++starts;
            }
        }
    };
    const auto wait = [&](uint32_t mask, uint32_t wanted, bool errors) {
        if (errors && (result_status & nak))
            return Transfer::nak;
        return (result_status & mask) == wanted ? Transfer::done : Transfer::timeout;
    };
    uint8_t out[128]{};
    assert(read_block(read, write, wait, 1, 0, out) == Transfer::done);
    assert(out[0] == 0 && out[127] == 127 && selector == 2);
    link = Link::unplugged;
    assert(read_block(read, write, wait, 1, 0, out) == Transfer::nak);
    assert(resets == 1 && selector == 2);
    link = Link::alive;
    assert(read_block(read, write, wait, 1, 3, out) == Transfer::done);
    assert(segment == 1 && out[0] == 129 && out[127] == 0);
    assert(starts == 2 && stops == 2 && selector == 2);
    link = Link::hung;
    assert(read_block(read, write, wait, 1, 0, out) == Transfer::timeout);
    assert(selector == 0);
}

void sum_block(uint8_t* bytes) {
    bytes[127] = 0;
    for (size_t i = 0; i < 127; ++i)
        bytes[127] -= bytes[i];
}

int main(int argc, char** argv) {
    check_gmbus();
    tunix::intel_display::SinkPresence presence;
    assert(!presence.missing(false) && !presence.missing(false) && presence.connected());
    assert(!presence.missing(true) && presence.connected());
    assert(!presence.found() && !presence.missing(true) && presence.connected());
    assert(presence.missing(true) && !presence.connected());
    assert(!presence.missing(true) && presence.found() && presence.connected());
    presence.detach();
    assert(!presence.connected() && presence.found());

    assert(argc == 3);
    std::ifstream file(argv[1], std::ios::binary);
    std::vector<uint8_t> data(std::istreambuf_iterator<char>(file), {});
    assert(data.size() == 256);
    Sink sink;
    assert(inspect(data.data(), sink) && sink.extensions == 1);
    // A viewer resize may change physical dimensions and timings while
    // retaining the same sink. A bad checksum never supplies an identity.
    auto changed = data;
    const auto key = identity(data.data());
    assert(key);
    changed[21] ^= 1;
    assert(!identity(changed.data()));
    sum_block(changed.data());
    assert(identity(changed.data()) == key);
    changed[12] ^= 1; // serial number
    sum_block(changed.data());
    assert(identity(changed.data()) && identity(changed.data()) != key);
    std::vector<Timing> modes;
    auto visit = [&](const Timing& mode, bool) {
        modes.push_back(mode);
        return true;
    };
    assert(timings(data.data(), 0, visit));
    assert(timings(data.data() + 128, 1, visit));
    assert(modes.front().width == 1920 && modes.front().height == 1080 &&
           modes.front().clock_khz == 148500 && modes.front().refresh_mhz() == 60000);

    auto* base = data.data();
    base[38] = 1280 / 8 - 31;
    base[39] = 2 << 6; // 5:4 standard timing.
    base[40] = 1600 / 8 - 31;
    base[41] = 1 << 6; // 4:3 standard timing.
    sum_block(base);
    modes.clear();
    assert(timings(base, 0, visit));
    bool tall = false, classic = false;
    for (auto mode : modes) {
        tall |= mode.width == 1280 && mode.height == 1024 && mode.clock_khz == 108000;
        classic |= mode.width == 1600 && mode.height == 1200 && mode.clock_khz == 162000;
    }
    assert(tall && classic);

    uint8_t* cta = data.data() + block_size;
    std::fill_n(cta, block_size, 0);
    cta[0] = 2;
    cta[1] = 3;
    cta[2] = 9;
    cta[4] = (2u << 5) | 4;
    cta[5] = 4;   // 720p60
    cta[6] = 60;  // same geometry at 24 Hz
    cta[7] = 90;  // 2560x1080@60
    cta[8] = 194; // 8K mode in extended VIC table
    sum_block(cta);
    modes.clear();
    assert(timings(cta, 1, visit));
    assert(modes.size() == 8);
    assert(modes[0].width == 1280 && modes[0].refresh_mhz() == 60000);
    assert(modes[1].width == 1280 && modes[1].refresh_mhz() == 59940);
    assert(modes[2].width == 1280 && modes[2].refresh_mhz() == 24000);
    assert(modes[4].width == 2560 && modes[4].height == 1080);
    assert(modes[6].width == 7680);
    cta[127]++;
    assert(!timings(cta, 1, visit));

    // A DisplayID Type VII detailed ultrawide timing carries actual
    // porches, so it does not need an aspect or timing table lookup.
    std::fill_n(cta, block_size, 0);
    cta[0] = 0x70;
    cta[1] = 0x20;
    cta[2] = 23;
    cta[5] = 0x22;
    cta[7] = 20;
    auto* detailed = cta + 8;
    const auto edid_put16 = [detailed](size_t offset, unsigned number) {
        detailed[offset] = number;
        detailed[offset + 1] = number >> 8;
    };
    edid_put16(0, (241500 - 1) & 0xffff);
    detailed[2] = (241500 - 1) >> 16;
    detailed[3] = 0x80;
    edid_put16(4, 3440 - 1);
    edid_put16(6, 160 - 1);
    edid_put16(8, 0x8000 | (48 - 1));
    edid_put16(10, 32 - 1);
    edid_put16(12, 1440 - 1);
    edid_put16(14, 41 - 1);
    edid_put16(16, 3 - 1);
    edid_put16(18, 10 - 1);
    for (size_t i = 1; i < 28; ++i)
        cta[28] -= cta[i];
    sum_block(cta);
    modes.clear();
    assert(timings(cta, 1, visit) && modes.size() == 1);
    assert(modes[0] ==
           (Timing{241500, 3440, 3488, 3520, 3600, 1440, 1443, 1453, 1481, positive_hsync}));

    for (const auto crystal : {19200u, 24000u, 38400u}) {
        for (const auto frequency :
             {25175u, 74250u, 108000u, 148500u, 162000u, 241500u, 297000u, 594000u}) {
            ComboDpll plan;
            assert(plan_combo_dpll(frequency, crystal, plan));
            assert(tmds_clock_khz(plan, crystal) == frequency);
        }
        ComboDpll plan;
        assert(!plan_combo_dpll(0, crystal, plan));
        assert(!plan_combo_dpll(UINT32_MAX, crystal, plan));
        assert(!tmds_clock_khz(plan, crystal));
    }

    const DisplayLatency latency{{4, 8, 12, 18, 27, 38}, 35};
    PlaneWatermarks wm;
    tunix_intel_mode mode{1,
                          sizeof(mode),
                          TU_INTEL_MODE_CHECK,
                          TU_INTEL_MODE_PHSYNC,
                          0,
                          71000,
                          0,
                          1280,
                          1328,
                          1360,
                          1440,
                          800,
                          803,
                          809,
                          823};
    assert(plan_watermarks(mode, latency, 2048, true, wm));
    // Linear 1280 pixels consume 11 DDB blocks per scanline with the
    // hardware's extra block. A 39-us SAGV wake crosses two scanlines.
    assert((wm.level[0] & 4095) == 11 && wm.line_time == 163);
    assert((wm.sagv & 4095) == 23);
    assert((wm.sagv_trans & 4095) == 37);
    assert(!plan_watermarks(mode, latency, 11, true, wm));
    mode.vtotal = 803;
    assert(!plan_watermarks(mode, latency, 2048, true, wm));

    std::ifstream definitions(argv[2], std::ios::binary);
    std::vector<uint8_t> children(std::istreambuf_iterator<char>(definitions), {});
    std::vector<uint8_t> vbt(73 + children.size());
    const auto put16 = [&](size_t i, unsigned n) {
        vbt[i] = n;
        vbt[i + 1] = n >> 8;
    };
    __builtin_memcpy(vbt.data(), "$VBT", 4);
    put16(22, 48);
    put16(24, vbt.size());
    vbt[28] = 48;
    __builtin_memcpy(vbt.data() + 48, "BIOS_DATA_BLOCK ", 16);
    put16(64, 256);
    put16(66, 22);
    put16(68, vbt.size() - 48);
    vbt[70] = 2;
    put16(71, children.size());
    std::copy(children.begin(), children.end(), vbt.begin() + 73);
    assert(adln_ddc_route(vbt.data(), vbt.size(), 0).pin == 1);
    assert(adln_ddc_route(vbt.data(), vbt.size(), 1).pin == 2);
    assert(!adln_ddc_route(vbt.data(), vbt.size() - 1, 0).pin);
    assert(!adln_ddc_route(vbt.data(), vbt.size(), 4).pin);
    // Change the HDMI-B child to HDMI-A to create a conflicting route with
    // two pins. Restore it and then exchange the firmware pin assignments.
    size_t hdmi_a = 0, hdmi_b = 0;
    for (size_t i = 73 + 5; i < vbt.size(); i += children[4]) {
        if (!(vbt[i + 2] & 16))
            continue;
        if (vbt[i + 16] == 0)
            hdmi_a = i;
        else if (vbt[i + 16] == 1)
            hdmi_b = i;
    }
    assert(hdmi_a && hdmi_b);
    vbt[hdmi_b + 16] = 0;
    assert(!adln_ddc_route(vbt.data(), vbt.size(), 0).pin);
    vbt[hdmi_b + 16] = 1;
    vbt[hdmi_b + 19] = 1;
    vbt[hdmi_a + 19] = 2;
    vbt[hdmi_a + 7] = 2u << 5;
    assert(adln_ddc_route(vbt.data(), vbt.size(), 0).max_tmds_khz == 165000);
    assert(adln_ddc_route(vbt.data(), vbt.size(), 0).pin == 2);
    assert(adln_ddc_route(vbt.data(), vbt.size(), 1).pin == 1);
}
