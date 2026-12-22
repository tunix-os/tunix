// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_resources.hpp>
#include <kernel/pci_acquisition.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace kernel::pci;

namespace {
struct Fake {
    uint32_t bars[6]{0x80000000, 0xc001, 0x1000000c, 8, 0, 0};
    uint32_t masks[6]{0xfffff000, 0xffffff01, 0xffe0000c, UINT32_MAX, 0, 0};
    uint16_t command = 0x103;
    unsigned calls = 0, fail_at = 0, writes = 0;
    bool bad_restore = false;
    unsigned claims = 0, config_claims = 0, quiesces = 0, deny_claim = 0;
    bool deny_quiesce = false;

    static bool configuration(void* p, size_t i, uint64_t owner) {
        auto& s = *static_cast<Fake*>(p);
        assert(i == 0 && owner == 7 && !s.writes);
        ++s.config_claims;
        return true;
    }

    static bool resource(void* p, size_t, const Bar&, uint64_t, kernel::device::ResourceToken&) {
        auto& s = *static_cast<Fake*>(p);
        assert(s.config_claims == 1 && !s.writes && !s.quiesces);
        return ++s.claims != s.deny_claim;
    }

    static bool describe(void*, const Function&, Bar* bars, size_t& count) {
        bars[0] = {{0x80000000, 0x80001000}, 0, false, false, false};
        bars[1] = {{0xc000, 0xc100}, 1, true, false, false};
        bars[2] = {{0x810000000, 0x810200000}, 2, false, true, true};
        count = 3;
        return true;
    }

    static bool quiesce(void* p, ConfigWriter, const Function&) {
        auto& s = *static_cast<Fake*>(p);
        assert(s.claims == 3 && !s.writes);
        ++s.quiesces;
        return !s.deny_quiesce;
    }

    static bool read(void* context, Address, uint16_t offset, unsigned width, uint32_t& value) {
        auto& s = *static_cast<Fake*>(context);
        if (++s.calls == s.fail_at) {
            return false;
        }
        if (offset == 0) {
            value = 0x00051b36;
        } else if (offset == 4) {
            assert(width == 2);
            value = s.command;
        } else if (offset == 0xe) {
            assert(width == 1);
            value = 0;
        } else {
            assert(width == 4 && offset >= 0x10 && offset <= 0x24);
            const unsigned i = (offset - 0x10) / 4;
            value = s.bars[i] == UINT32_MAX ? s.masks[i] : s.bars[i];
        }
        return true;
    }

    static bool write(void* context, Address, uint16_t offset, unsigned width, uint32_t value) {
        auto& s = *static_cast<Fake*>(context);
        ++s.writes;
        const bool fail = ++s.calls == s.fail_at;
        // A reported failure can happen after the hardware mutation.
        if (offset == 4) {
            assert(width == 2 && !(value & 4)); // Never W1C status or BME.
            s.command = value;
        } else {
            assert(!(s.command & 7));
            assert(width == 4 && offset >= 0x10 && offset <= 0x24);
            const unsigned i = (offset - 0x10) / 4;
            if (s.bad_restore && value != UINT32_MAX) {
                return false;
            }
            s.bars[i] = value;
        }
        return !fail;
    }

    ConfigWriter transport() {
        return {{this, read, 4096}, write};
    }
};
}

static void acquisition_tests() {
    static Catalog catalog;
    static Inventory inventory;
    catalog.epoch = 9;
    assert(inventory.functions.ensure(1) && catalog.records.ensure(1));
    catalog.count = inventory.count = 1;
    catalog.records[0].address = {7, 32, 5, 0};
    auto& f = inventory.functions[0];
    f.address = catalog.records[0].address;
    f.vendor = 0x1b36;
    f.device_id = 5;
    Fake original;
    std::memcpy(f.bars, original.bars, sizeof(f.bars));
    auto run = [&](Fake& fake, DeviceAcquisition& result, uint64_t epoch = 9) {
        return acquire_device(catalog, inventory, epoch, 1, 7, fake.transport(),
                              {&fake, Fake::describe, Fake::quiesce},
                              {&fake, Fake::configuration, Fake::resource}, result);
    };
    Fake fake;
    fake.command |= 4;
    DeviceAcquisition good;
    assert(run(fake, good) && good.state == AcquisitionState::acquired && !(fake.command & 4));
    assert(good.hardware_published && good.probe.count == 3 && fake.quiesces == 1);
    assert(!run(fake, good)); // A retained/acquired record is never reused.
    for (unsigned failure = 1; failure <= fake.calls; ++failure) {
        Fake failed;
        failed.command |= 4;
        failed.fail_at = failure;
        DeviceAcquisition result;
        assert(!run(failed, result) && result.state == AcquisitionState::retained);
        assert(result.epoch == 9 && result.owner == 7);
    }
    Fake stale;
    DeviceAcquisition empty;
    assert(!run(stale, empty, 8) && empty.state == AcquisitionState::empty && !stale.calls);
    Fake moved;
    moved.bars[0] += 4096;
    DeviceAcquisition mismatch;
    assert(!run(moved, mismatch) && !moved.quiesces && !moved.writes);
    Fake denied;
    denied.deny_claim = 2;
    DeviceAcquisition partial;
    assert(!run(denied, partial) && partial.state == AcquisitionState::retained &&
           denied.claims == 2 && !denied.quiesces && !denied.writes);
    Fake wrong_extent;
    wrong_extent.masks[0] = 0xffffe000;
    DeviceAcquisition extent;
    assert(!run(wrong_extent, extent) && extent.probe.disabled && extent.hardware_published);
    Fake active;
    active.deny_quiesce = true;
    DeviceAcquisition busy;
    assert(!run(active, busy) && busy.hardware_published && !active.writes);
}

int main() {
    acquisition_tests();
    Fake initial;
    Fake io;
    BarProbe probe;
    assert(probe_quiescent(io.transport(), {0, 0, 5, 0}, probe) == ProbeError::none);
    assert(probe.disabled && probe.published && !probe.uncertain && probe.count == 3);
    assert(probe.bars[0].range.end - probe.bars[0].range.begin == 4096);
    assert(probe.bars[1].io && probe.bars[1].range.end == 0xc100);
    assert(probe.bars[2].wide && probe.bars[2].prefetch);
    assert(probe.bars[2].range.begin == 0x810000000ull);
    assert(probe.bars[2].range.end - probe.bars[2].range.begin == 0x200000);
    assert(!std::memcmp(io.bars, initial.bars, sizeof(io.bars)));
    const auto calls = io.calls;
    assert(restore_decoding(io.transport(), probe));
    assert(io.command == initial.command && !probe.disabled);
    for (unsigned failure = 1; failure <= calls; ++failure) {
        io = initial;
        io.fail_at = failure;
        const auto error = probe_quiescent(io.transport(), {0, 0, 5, 0}, probe);
        assert(error != ProbeError::none);
        if (probe.published) {
            assert(!(io.command & 7));
            assert(probe.uncertain || !std::memcmp(io.bars, initial.bars, sizeof(io.bars)));
        } else {
            assert(io.writes == 0);
        }
    }
    io = initial;
    io.command |= 4;
    assert(probe_quiescent(io.transport(), {}, probe) == ProbeError::active && !io.writes);
    io = initial;
    io.bars[5] = 4;
    assert(probe_quiescent(io.transport(), {}, probe) == ProbeError::malformed && !io.writes);
    io = initial;
    io.masks[0] = 0xfff0f000;
    assert(probe_quiescent(io.transport(), {}, probe) == ProbeError::malformed);
    assert(!probe.uncertain && !std::memcmp(io.bars, initial.bars, sizeof(io.bars)));
    io = initial;
    io.masks[0] = UINT32_MAX;
    assert(probe_quiescent(io.transport(), {}, probe) == ProbeError::malformed);
    io = initial;
    io.bars[0] = 0; // Implemented but unassigned, never silently map page zero.
    assert(probe_quiescent(io.transport(), {}, probe) == ProbeError::malformed);
    io = initial;
    io.masks[1] = 0xff01; // 16-bit I/O mask.
    assert(probe_quiescent(io.transport(), {}, probe) == ProbeError::none);
    assert(probe.bars[1].range.end == 0xc100);
    io = initial;
    io.bad_restore = true;
    assert(probe_quiescent(io.transport(), {}, probe) == ProbeError::restoration);
    assert(probe.uncertain && !restore_decoding(io.transport(), probe));
    io = initial;
    assert(probe_quiescent(io.transport(), {}, probe) == ProbeError::none);
    io.bars[0] += 4096;
    assert(!restore_decoding(io.transport(), probe) && probe.uncertain);
    io = initial;
    assert(probe_quiescent(io.transport(), {}, probe) == ProbeError::none);
    io.fail_at = io.calls + 9; // Eight verification reads, then command write.
    assert(!restore_decoding(io.transport(), probe) && probe.uncertain && !(io.command & 7));
    std::puts(
        "PASS: BAR sizing, 64-bit pairs, I/O widths, failure rollback and uncertain restoration");
}
