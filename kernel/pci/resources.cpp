// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_resources.hpp>

namespace kernel::pci {
namespace {
bool read(ConfigWriter io, Address a, uint16_t offset, unsigned width, uint32_t& value) {
    return io.config.read && valid_access(a, offset, width, io.config.bytes) &&
           io.config.read(io.config.context, a, offset, width, value);
}

bool write(ConfigWriter io, Address a, uint16_t offset, unsigned width, uint32_t value) {
    return io.write && valid_access(a, offset, width, io.config.bytes) &&
           io.write(io.config.context, a, offset, width, value);
}

bool verify(ConfigWriter io, const BarProbe& probe) {
    uint32_t value;
    if (!read(io, probe.address, 0, 4, value) || value != probe.identity ||
        !read(io, probe.address, 4, 2, value) || value != (probe.command & ~3u)) {
        return false;
    }
    for (unsigned i = 0; i < 6; ++i) {
        if (!read(io, probe.address, 0x10 + i * 4, 4, value) || value != probe.saved[i]) {
            return false;
        }
    }
    return true;
}

bool decode(BarProbe& probe, unsigned index, uint32_t low, uint32_t high) {
    const auto saved = probe.saved[index];
    const bool io = saved & 1;
    const bool wide = !io && (saved & 6) == 4;
    const uint32_t flags = io ? 3 : 15;
    if ((low & flags) != (saved & flags) || low == UINT32_MAX) {
        return false;
    }
    uint64_t mask = low & ~flags;
    uint64_t base = saved & ~flags;
    if (wide) {
        mask |= uint64_t(high) << 32;
        base |= uint64_t(probe.saved[index + 1]) << 32;
    } else {
        // Some 16-bit I/O BARs hardwire the upper half to zero.
        if (io && !(mask & 0xffff0000)) {
            mask |= 0xffff0000;
        }
        mask |= 0xffffffff00000000;
    }
    if (!wide && !(low & ~flags)) {
        return saved == 0; // Unimplemented BAR, never an invented zero-size claim.
    }
    const uint64_t size = (~(mask | flags)) + flags + 1;
    if (!size || (size & (size - 1)) ||
        (mask & ~uint64_t(flags)) != (~(size - 1) & ~uint64_t(flags)) || !base ||
        (base & (size - 1))) {
        return false;
    }
    device::Range range;
    if (!device::Range::from_size(base, size, range) || (io && range.end > 65536) ||
        (!wide && range.end > (1ull << 32))) {
        return false;
    }
    probe.bars[probe.count++] = {range, uint8_t(index), io, wide, !io && bool(saved & 8)};
    return true;
}
}

ProbeError probe_quiescent(ConfigWriter io, Address address, BarProbe& probe) {
    probe = {};
    probe.address = address;
    uint32_t identity, header, command;
    if (!io.write || !read(io, address, 0, 4, identity) || !read(io, address, 0xe, 1, header) ||
        !read(io, address, 4, 2, command)) {
        return ProbeError::inaccessible;
    }
    if ((identity & 0xffff) == 0xffff || !(identity & 0xffff) || (header & 0x7f)) {
        return ProbeError::invalid;
    }
    if (command & 4) {
        return ProbeError::active;
    }
    probe.identity = identity;
    probe.command = command;
    for (unsigned i = 0; i < 6; ++i) {
        if (!read(io, address, 0x10 + i * 4, 4, probe.saved[i])) {
            return ProbeError::inaccessible;
        }
    }
    for (unsigned i = 0; i < 6; ++i) {
        const auto value = probe.saved[i];
        if ((value & 1) ? bool(value & 2) : ((value & 6) != 0 && (value & 6) != 4)) {
            return ProbeError::malformed;
        }
        if (!(value & 1) && (value & 6) == 4 && ++i == 6) {
            return ProbeError::malformed;
        }
    }
    // Publish before the first write, even if the adapter cannot confirm it.
    probe.published = true;
    ProbeError error = ProbeError::none;
    const bool stopped = write(io, address, 4, 2, command & ~3u);
    uint32_t observed;
    probe.disabled = read(io, address, 4, 2, observed) && observed == (command & ~3u);
    if (!stopped || !probe.disabled) {
        probe.uncertain = !probe.disabled;
        return ProbeError::inaccessible;
    }
    for (unsigned i = 0; i < 6; ++i) {
        const bool wide = !(probe.saved[i] & 1) && (probe.saved[i] & 6) == 4;
        uint32_t low = 0, high = 0;
        if (!write(io, address, 0x10 + i * 4, 4, UINT32_MAX) ||
            (wide && !write(io, address, 0x14 + i * 4, 4, UINT32_MAX)) ||
            !read(io, address, 0x10 + i * 4, 4, low) ||
            (wide && !read(io, address, 0x14 + i * 4, 4, high))) {
            error = ProbeError::inaccessible;
            break;
        }
        if (!decode(probe, i, low, high)) {
            error = ProbeError::malformed;
            break;
        }
        if (wide) {
            ++i;
        }
    }
    // Restore high halves before low halves. Never turn decoding back on until
    // the complete original layout and device identity have been read back.
    bool restored = true;
    for (unsigned i = 6; i--;) {
        if (!write(io, address, 0x10 + i * 4, 4, probe.saved[i])) {
            restored = false;
        }
    }
    restored = verify(io, probe) && restored;
    if (!restored) {
        probe.uncertain = true;
        error = ProbeError::restoration;
    }
    if (error != ProbeError::none) {
        probe.count = 0;
    }
    return error;
}

bool restore_decoding(ConfigWriter io, BarProbe& probe) {
    if (!probe.published || !probe.disabled || probe.uncertain || (probe.command & 4) ||
        !verify(io, probe)) {
        probe.uncertain |= probe.published;
        return false;
    }
    uint32_t observed;
    probe.disabled = false;
    if (!write(io, probe.address, 4, 2, probe.command) ||
        !read(io, probe.address, 4, 2, observed) || observed != probe.command) {
        // A failed write may have reached the device. Preserve all claims.
        probe.uncertain = true;
        const bool stopped = write(io, probe.address, 4, 2, probe.command & ~3u);
        probe.disabled =
            read(io, probe.address, 4, 2, observed) && observed == (probe.command & ~3u) && stopped;
        return false;
    }
    probe.disabled = false;
    return true;
}
}
