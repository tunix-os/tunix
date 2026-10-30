#include <kernel/controller_handoff.hpp>
#include <cassert>
#include <cstdio>
#include <vector>
using namespace kernel::device;

struct Fixture {
    uint32_t words[1024]{};
    std::vector<unsigned> writes;
    uint64_t time = 0;
    unsigned calls = 0, fail_read = 0, fail_write = 0;
    bool nvme = true, stuck = false, frozen = false, bios_stuck = false;

    static bool read(void* p, uint32_t at, uint32_t& value) {
        auto& f = *static_cast<Fixture*>(p);
        assert(at < sizeof(f.words) && !(at & 3));
        if (++f.calls == f.fail_read)
            return false;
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
            f.time += 100000;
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

int main() {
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
