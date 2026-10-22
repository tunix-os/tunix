#include <kernel/pci_resources.hpp>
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

int main() {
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
