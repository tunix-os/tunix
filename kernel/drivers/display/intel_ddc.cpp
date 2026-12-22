// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "intel_ddc.hpp"
#include "intel_gmbus.hpp"

#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/thread.hpp>
#include <kernel/virtual_memory.hpp>

namespace kernel::device::intel_display {
namespace {

uint32_t le16(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8);
}

uint32_t le32(const uint8_t* p) {
    return le16(p) | (le16(p + 2) << 16);
}

uint64_t le64(const uint8_t* p) {
    return le32(p) | (uint64_t(le32(p + 4)) << 32);
}

bool firmware(uint64_t address, uint8_t* destination, size_t size) {
    if (!address || size > UINT64_MAX - address)
        return false;
    while (size) {
        const auto count = size < memory::page_size ? size : memory::page_size;
        if (!memory::copy_firmware(memory::boot_information(), {address}, destination, count))
            return false;
        address += count;
        destination += count;
        size -= count;
    }
    return true;
}

// Intel OpRegion v2, as used by Linux v6.12 intel_opregion.c. RVDA
// changed from an absolute address to an OpRegion-relative offset in 2.1.
bool vbt_location(uint32_t opregion, uint64_t& address, size_t& available) {
    uint8_t header[0x100];
    if (!firmware(opregion, header, sizeof(header)) ||
        __builtin_memcmp(header, "IntelGraphicsMem", 16) || le32(header + 16) < 8)
        return false;
    const auto mailboxes = le32(header + 0x58);
    const auto major = header[23], minor = header[22];
    if (major >= 2 && (mailboxes & (1u << 2))) {
        uint8_t raw_vbt[12];
        if (!firmware(uint64_t(opregion) + 0x3ba, raw_vbt, sizeof(raw_vbt)))
            return false;
        const auto location = le64(raw_vbt);
        const auto bytes = le32(raw_vbt + 8);
        if (location && bytes) {
            const auto relative = major > 2 || minor >= 1;
            if (relative && (location < 0x2000 || location > UINT64_MAX - opregion))
                return false;
            address = relative ? opregion + location : location;
            available = bytes;
            return true;
        }
    }
    address = uint64_t(opregion) + 0x400;
    available = (mailboxes & (1u << 4) ? 0x1c00 : 0x2000) - 0x400;
    return true;
}

// Intel GMBUS definitions and transfer sequence from i915 v6.12
// intel_gmbus_regs.h and intel_gmbus.c (MIT, Copyright Intel Corporation).
constexpr uint32_t pch_gmbus_page = 0xc5000;
using namespace gmbus;

Transfer wait(volatile uint32_t* regs, uint32_t mask, uint32_t wanted, bool check_error = true) {
    // i915 allows 50 ms for a GMBUS message and 10 ms to reach idle.
    const auto start = clock::now();
    const auto deadline = start + (mask == active ? 10000000 : 50000000);
    do {
        const auto sample = regs[status];
        if (check_error && (sample & nak))
            return Transfer::nak;
        if (sample == UINT32_MAX || (check_error && (sample & stall)))
            break;
        if ((sample & mask) == wanted)
            return Transfer::done;
        const auto now = clock::now();
        if (now - start < 30000)
            asm volatile("pause");
        else
            thread::sleep_until(now + 100000);
    } while (clock::now() < deadline);
    return Transfer::timeout;
}

}

DdcRoute adln_ddc_route(const uint8_t* vbt, size_t length, unsigned port) {
    // i915 intel_bios.c and intel_vbt_defs.h: BDB_GENERAL_DEFINITIONS,
    // XELPD combo DDI mapping and ADL-P DDC pin codes. Type-C and DP AUX
    // have separate transports and are outside this combo TMDS backend.
    if (port > 1 || length < 48 || __builtin_memcmp(vbt, "$VBT", 4))
        return {};
    const size_t header = le16(vbt + 22), size = le16(vbt + 24), bdb = le32(vbt + 28);
    if (header < 48 || size > length || bdb < header || bdb > size || size - bdb < 22 ||
        __builtin_memcmp(vbt + bdb, "BIOS_DATA_BLOCK ", 16))
        return {};
    const auto version = le16(vbt + bdb + 16);
    if (version < 155)
        return {};
    const auto start = le16(vbt + bdb + 18), bytes = le16(vbt + bdb + 20);
    if (start < 22 || start > bytes || bytes > size - bdb)
        return {};
    const auto* table = vbt + bdb;
    for (size_t i = start; i < bytes;) {
        if (bytes - i < 3)
            return {};
        const auto kind = table[i];
        size_t count = le16(table + i + 1);
        i += 3;
        // BDB_MIPI_SEQUENCE v3 carries a 32-bit length in its body.
        if (kind == 53 && bytes - i >= 5 && table[i] >= 3)
            count = le32(table + i + 1);
        if (count > bytes - i)
            return {};
        if (kind != 2) {
            i += count;
            continue;
        }
        // Like i915's find_raw_section(), stop at the requested section;
        // unrelated optional blocks are outside this parser's contract.
        if (count < 5)
            return {};
        const size_t stride = table[i + 4];
        if (stride < 33 || (count - 5) % stride)
            return {};
        DdcRoute route{};
        for (size_t child = i + 5; child < i + count; child += stride) {
            const auto* record = table + child;
            const auto type = le16(record + 2);
            const auto dvo = record[16];
            const auto raw_pin = record[19];
            if (!(type & (1u << 4)) || (type & (1u << 11)) ||
                (dvo != port && dvo != (port == 0 ? 10u : 7u)))
                continue;
            constexpr unsigned limits[]{0, 297000, 165000, 594000, 340000, 300000};
            const auto rate = version >= 204 ? unsigned(record[7] >> 5) : 0u;
            if ((raw_pin != 1 && raw_pin != 2) || (version >= 192 && (record[23] & 4)) ||
                rate >= sizeof(limits) / sizeof(*limits) ||
                (route.pin && (raw_pin != route.pin || limits[rate] != route.max_tmds_khz)))
                return {};
            route = {raw_pin, limits[rate]};
        }
        return route;
    }
    return {};
}

void Ddc::discover(uint32_t opregion, uint64_t bar, unsigned ddi) {
    uint64_t address;
    size_t available;
    uint8_t header[48];
    if (!vbt_location(opregion, address, available) || available < sizeof(header) ||
        !firmware(address, header, sizeof(header)))
        return;
    const size_t bytes = le16(header + 24);
    OwnedArray<uint8_t> vbt;
    if (bytes < sizeof(header) || bytes > available || !vbt.allocate(bytes) ||
        !firmware(address, vbt.data, bytes))
        return;
    const auto detected = adln_ddc_route(vbt.data, bytes, ddi);
    if (!detected.pin)
        return;
    const auto map = memory::map_device({bar + pch_gmbus_page}, 1);
    if (!map.base)
        return;
    registers = static_cast<volatile uint32_t*>(map.base);
    route = detected;
    KLOG(info, "intel-display", "inherited TMDS DDI=%u VBT GMBUS pin=%u max-TMDS=%u", uint64_t(ddi),
         uint64_t(route.pin), uint64_t(route.max_tmds_khz));
}

bool Ddc::read(unsigned block, uint8_t* result) const {
    if (!registers || block > UINT8_MAX)
        return false;
    const auto read_reg = [this](unsigned index) { return registers[index]; };
    const auto write_reg = [this](unsigned index, uint32_t value) { registers[index] = value; };
    const auto wait_reg = [this](uint32_t mask, uint32_t value, bool errors) {
        return wait(registers, mask, value, errors);
    };
    auto state = read_block(read_reg, write_reg, wait_reg, route.pin, block, result);
    if (state == Transfer::nak)
        state = read_block(read_reg, write_reg, wait_reg, route.pin, block, result);
    if (state != Transfer::done)
        return false;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; ++i)
        sum += result[i];
    return sum == 0;
}

}
