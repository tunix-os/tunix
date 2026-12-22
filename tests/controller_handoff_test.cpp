// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/drivers/handoff.hpp>
#include <cassert>
#include <cstdio>
#include <vector>
using namespace kernel::device;

struct Fixture {
    uint32_t words[(0x100 + 32 * 0x80) / 4]{};
    std::vector<unsigned> writes;
    uint64_t time = 0, tick = 100000;
    unsigned calls = 0, fail_read = 0, fail_write = 0;
    bool nvme = true, stuck = false, frozen = false, bios_stuck = false;

    static bool read(void* p, uint32_t at, uint32_t& value) {
        auto& f = *static_cast<Fixture*>(p);
        assert(at < sizeof(f.words) && !(at & 3));
        if (++f.calls == f.fail_read)
            return false;
        if (f.nvme && at == 0x1c && f.tick == 1 && f.time < 110000)
            value = 1; // Controller still processing a normal shutdown.
        else
            value = f.words[at / 4];
        return true;
    }

    static bool write(void* p, uint32_t at, uint32_t value) {
        auto& f = *static_cast<Fixture*>(p);
        assert(at < sizeof(f.words) && !(at & 3));
        f.writes.push_back(at);
        if (f.writes.size() == f.fail_write)
            return false;
        f.words[at / 4] = value;
        if (f.nvme && !f.stuck && at == 0x14)
            f.words[0x1c / 4] = value & 1 ? 9 : 0;
        if (!f.nvme && at == 0x800 && !f.bios_stuck)
            f.words[0x800 / 4] &= ~(1u << 16);
        if (!f.nvme && at == 0x40 && !f.stuck)
            f.words[0x44 / 4] = 1;
        return true;
    }

    static uint64_t now(void* p) {
        return static_cast<Fixture*>(p)->time;
    }

    static void pause(void* p) {
        auto& f = *static_cast<Fixture*>(p);
        if (!f.frozen)
            f.time += f.tick;
    }

    ControllerControl io() {
        return {{this, sizeof(words), read}, write, now, pause};
    }

    Fixture() {
        words[0] = 1;
        words[2] = 0x10400;
        words[0x14 / 4] = 0x460001;
        words[7] = 1;
    }

    void xhci() {
        nvme = false;
        for (auto& w : words)
            w = 0;
        words[0] = 0x1100040;
        words[4] = 0x200u << 16;
        words[0x40 / 4] = 13;
        words[0x800 / 4] = 1 | (1u << 16);
        words[0x804 / 4] = 0xe000e011;
    }
};

// Intel-style message-only timers retain bit 14. Exercise the actual driver
// protocol, including failed transport operations and an interrupt gate that
// refuses to clear; merely accepting the observed 0xcc000 is insufficient.
struct HpetFixture {
    uint32_t words[1024]{};
    unsigned reads = 0, writes = 0, fail_read = 0, fail_write = 0;
    bool stuck = false;

    HpetFixture() {
        words[0] = 0x8086a701;
        words[1] = 0x31aba85;
        words[4] = 1; // Main counter must remain enabled.
        for (unsigned i = 0; i < 8; ++i) {
            words[(0x100 + i * 0x20) / 4] = (i >= 4 ? 0xcc000 : 0x8000) | 4;
            words[(0x108 + i * 0x20) / 4] = 0x12345678;
        }
    }

    ControllerControl io() {
        return {{this, sizeof(words),
                 [](void* p, uint32_t at, uint32_t& v) {
                     auto& f = *static_cast<HpetFixture*>(p);
                     assert(at < sizeof(f.words) && !(at & 3));
                     if (++f.reads == f.fail_read)
                         return false;
                     v = f.words[at / 4];
                     return true;
                 }},
                [](void* p, uint32_t at, uint32_t v) {
                    auto& f = *static_cast<HpetFixture*>(p);
                    assert(at >= 0x100 && at <= 0x1e0 && !((at - 0x100) % 0x20));
                    if (++f.writes == f.fail_write)
                        return false;
                    // Routing is immutable for timer 4 and above.
                    if (at >= 0x180)
                        v |= 1u << 14;
                    if (f.stuck && at == 0x180)
                        v |= 4;
                    f.words[at / 4] = v;
                    return true;
                },
                nullptr,
                nullptr};
    }
};

void test_hpet() {
    HpetFixture good;
    ControllerStop r;
    assert(stop_hpet_interrupts(good.io(), r) && r.state == StopState::stopped);
    assert(good.words[4] == 1 && good.writes == 8);
    for (unsigned i = 0; i < 8; ++i) {
        assert(good.words[(0x100 + i * 0x20) / 4] == (i >= 4 ? 0xcc000u : 0x8000u));
        assert(good.words[(0x108 + i * 0x20) / 4] == 0x12345678);
    }
    assert(!stop_hpet_interrupts(good.io(), r));
    for (unsigned i = 1; i <= good.reads; ++i) {
        HpetFixture f;
        f.fail_read = i;
        ControllerStop out;
        assert(!stop_hpet_interrupts(f.io(), out));
        assert(out.state == (out.published ? StopState::retained : StopState::refused));
    }
    for (unsigned i = 1; i <= good.writes; ++i) {
        HpetFixture f;
        f.fail_write = i;
        ControllerStop out;
        assert(!stop_hpet_interrupts(f.io(), out));
        assert(out.state == StopState::retained && out.published);
    }
    HpetFixture stuck;
    stuck.stuck = true;
    ControllerStop out;
    assert(!stop_hpet_interrupts(stuck.io(), out) && out.error == StopError::changed);
    assert(out.state == StopState::retained);
    HpetFixture short_map;
    auto io = short_map.io();
    io.registers.bytes = 0x1e0;
    ControllerStop short_out;
    assert(!stop_hpet_interrupts(io, short_out) && !short_map.writes);
}

static void test_ahci() {
    Fixture f;
    f.nvme = false;
    f.words[1] = 0x80000002;
    f.words[3] = 1;
    f.words[0x118 / 4] = 0x11;
    ControllerStop stopped;
    assert(stop_ahci(f.io(), stopped) && stopped.state == StopState::stopped);
    assert(f.words[1] == 0x80000000 && !f.words[0x118 / 4]);
    assert((f.writes == std::vector<unsigned>{4, 0x114, 0x118, 0x118}));

    Fixture busy = f;
    busy.words[0x138 / 4] = 1;
    ControllerStop retained;
    assert(!stop_ahci(busy.io(), retained) && retained.state == StopState::retained &&
           retained.error == StopError::timeout);

    Fixture full = f;
    full.words[3] = UINT32_MAX;
    full.writes.clear();
    full.words[0x134 / 4] = UINT32_MAX;
    full.words[0x138 / 4] = UINT32_MAX;
    auto full_io = full.io();
    full_io.pause = [](void* p) {
        Fixture::pause(p);
        auto& f = *static_cast<Fixture*>(p);
        f.words[(f.time == f.tick ? 0x138 : 0x134) / 4] = 0;
    };
    ControllerStop all_ports;
    assert(stop_ahci(full_io, all_ports) && full.time == 2 * full.tick);
    assert(full.writes.size() == 1 + 3 * 32 && full.writes.back() == 0x1098);

    full.words[1] = UINT32_MAX;
    full.writes.clear();
    ControllerStop missing;
    assert(!stop_ahci(full.io(), missing) && full.writes.empty());

    Fixture short_bar = f;
    short_bar.words[3] = 1u << 6; // Port six lies beyond the chipset's 1-KiB BAR.
    ControllerStop refused;
    auto io = short_bar.io();
    io.registers.bytes = 1024;
    assert(!stop_ahci(io, refused) && !refused.published);

    Fixture bios = f;
    bios.words[9] = 1;
    bios.words[10] = 0x11;
    ControllerStop ownership;
    assert(!stop_ahci(bios.io(), ownership) && ownership.error == StopError::timeout);
    assert(bios.writes.back() == 0x28);
}

int main() {
    Fixture fast_poll;
    fast_poll.words[2] = 0x30000;
    fast_poll.tick = 1;
    ControllerStop normal;
    assert(stop_nvme(fast_poll.io(), normal) && fast_poll.time == 110000);
    test_ahci();
    test_hpet();
    for (bool nvme : {true, false}) {
        Fixture good;
        if (!nvme)
            good.xhci();
        ControllerStop result;
        auto stop = nvme ? stop_nvme : stop_xhci;
        assert(stop(good.io(), result) && result.state == StopState::stopped && result.published);
        assert(!stop(good.io(), result)); // No reuse of a published record.
        auto writes = good.writes.size();
        auto reads = good.calls;
        for (unsigned i = 1; i <= writes; ++i) {
            Fixture f;
            if (!nvme)
                f.xhci();
            f.fail_write = i;
            ControllerStop r;
            assert(!stop(f.io(), r) && r.state == StopState::retained && r.published);
        }
        for (unsigned i = 1; i <= reads; ++i) {
            Fixture f;
            if (!nvme)
                f.xhci();
            f.fail_read = i;
            ControllerStop r;
            assert(!stop(f.io(), r));
            assert(r.state == (r.published ? StopState::retained : StopState::refused));
        }
        for (bool frozen : {false, true}) {
            Fixture f;
            if (!nvme)
                f.xhci();
            f.stuck = true;
            f.frozen = frozen;
            ControllerStop r;
            assert(!stop(f.io(), r) && r.error == StopError::timeout &&
                   r.state == StopState::retained);
        }
    }
    Fixture chain;
    chain.xhci();
    chain.words[0] = (0x130u << 16) | (chain.words[0] & 255);
    chain.words[4] = 128u << 16;
    for (unsigned i = 128; i < 512; ++i)
        chain.words[i] = 0x1fe;
    XhciState inventory{};
    assert(inspect_xhci(chain.io().registers, inventory) && inventory.legacy == 0x800);

    Fixture released;
    released.xhci();
    released.words[0x800 / 4] = 1;
    released.words[0x804 / 4] = 0;
    released.words[0x40 / 4] = 8;
    released.words[0x44 / 4] = 0x11;
    ControllerStop owned;
    assert(stop_xhci(released.io(), owned) && owned.state == StopState::stopped);
    assert(released.words[0x800 / 4] == ((1u << 24) | 1) && released.words[0x40 / 4] == 0);
    Fixture bios;
    bios.xhci();
    bios.bios_stuck = true;
    ControllerStop r;
    assert(!stop_xhci(bios.io(), r) && bios.writes.size() == 1);
    assert(bios.words[0x800 / 4] & (1u << 16)); // Never force BIOS release.
    Fixture smi;
    smi.xhci();
    ControllerStop smi_result;
    assert(stop_xhci(smi.io(), smi_result));
    assert(smi.words[0x804 / 4] == 0); // Never echo W1C events or retain SMI enables.
    Fixture compact;
    compact.xhci();
    compact.words[4] = 8u << 16;
    compact.words[8] = 0x02000402; // QEMU stores protocol caps before CAPLENGTH.
    compact.words[12] = 0x03000002;
    ControllerStop compact_result;
    assert(stop_xhci(compact.io(), compact_result));
    Fixture malformed;
    malformed.xhci();
    malformed.words[4] = 0xffffu << 16;
    ControllerStop bad;
    assert(!stop_xhci(malformed.io(), bad) && malformed.writes.empty());
    Fixture fatal;
    fatal.words[7] = 3;
    ControllerStop fatal_result;
    assert(!stop_nvme(fatal.io(), fatal_result) && fatal.writes.empty());
    Fixture disabled;
    disabled.words[0x14 / 4] = 0;
    disabled.words[7] = 0;
    ControllerStop off;
    assert(stop_nvme(disabled.io(), off) && disabled.writes.empty());
    Fixture missing;
    missing.words[0] = UINT32_MAX;
    ControllerStop absent;
    assert(!stop_nvme(missing.io(), absent) && missing.writes.empty());
    puts(
        "PASS: controller stop ordering, deadlines, no forced takeover and retained publication failures");
}
