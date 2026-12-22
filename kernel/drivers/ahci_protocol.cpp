// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ahci_protocol.hpp>

namespace kernel::ahci {
namespace {
uint16_t word(const uint8_t* data, unsigned index) {
    return uint16_t(data[index * 2]) | uint16_t(data[index * 2 + 1]) << 8;
}
}

bool identify(const uint8_t* data, size_t bytes, Identity& output) {
    if (!data || bytes != 512 || (word(data, 0) & 0x8000) || !(word(data, 49) & (1u << 9)) ||
        !(word(data, 49) & (1u << 8)))
        return false; // ATA with LBA and DMA, not packet/CHS devices.
    const auto commands = word(data, 83);
    if ((commands & 0xc000) != 0x4000 || !(commands & (1u << 10)))
        return false; // This initial transport requires LBA48.
    if (data[510] == 0xa5) {
        uint8_t sum = 0;
        for (size_t i = 0; i < bytes; ++i)
            sum += data[i];
        if (sum)
            return false;
    }
    uint64_t sectors = 0;
    for (unsigned i = 0; i < 4; ++i)
        sectors |= uint64_t(word(data, 100 + i)) << (16 * i);
    if (!sectors || sectors > (1ull << 48))
        return false;
    uint32_t sector_bytes = 512;
    if ((word(data, 106) & 0xd000) == 0x5000) {
        const uint64_t words = word(data, 117) | uint64_t(word(data, 118)) << 16;
        if (words <= 256 || !block::supported_sector_bytes(words * 2))
            return false;
        sector_bytes = words * 2;
    }
    Identity candidate{};
    candidate.geometry = {sectors, sector_bytes, 65536, true,
                          bool(commands & ((1u << 12) | (1u << 13)))};
    candidate.flush_ext = commands & (1u << 13);
    // ATA strings store the first character in each word's high byte.
    auto string = [&](unsigned first, char* text, size_t length) {
        for (size_t i = 0; i < length; ++i) {
            auto ch = data[first * 2 + (i ^ 1)];
            text[i] = ch >= 32 && ch <= 126 ? char(ch) : '?';
        }
        while (length && text[length - 1] == ' ')
            --length;
        text[length] = 0;
    };
    string(27, candidate.model, 40);
    string(10, candidate.serial, 20);
    output = candidate;
    return true;
}

bool encode(const Identity& identity, const block::Request& request, const Segment* segments,
            size_t count, bool address64, Command& output, Prdt* descriptors, size_t capacity) {
    if (block::validate(identity.geometry, request) != block::Error::none ||
        request.sectors > 65536 || request.lba >= (1ull << 48) ||
        request.sectors > (1ull << 48) - request.lba || count > max_segments ||
        (count > capacity || (count && (!segments || !descriptors))))
        return false;
    Command candidate{};
    candidate.flags = 5; // Register H2D FIS: five dwords; no ATAPI/prefetch/reset.
    candidate.fis[0] = 0x27;
    candidate.fis[1] = 0x80; // Command, port multiplier zero.
    if (request.operation == block::Operation::flush) {
        if (count)
            return false;
        candidate.fis[2] = identity.flush_ext ? 0xea : 0xe7;
    } else {
        if (!count)
            return false;
        const bool write = request.operation == block::Operation::write;
        candidate.flags |= write ? 1u << 6 : 0;
        candidate.fis[2] = write ? 0x35 : 0x25; // WRITE/READ DMA EXT.
        candidate.fis[7] = 0x40;                // LBA addressing.
        for (unsigned i = 0; i < 3; ++i) {
            candidate.fis[4 + i] = request.lba >> (8 * i);
            candidate.fis[8 + i] = request.lba >> (8 * (i + 3));
        }
        // ATA represents 65,536 sectors with a zero 16-bit count.
        candidate.fis[12] = request.sectors;
        candidate.fis[13] = request.sectors >> 8;
    }
    uint64_t bytes = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& segment = segments[i];
        if (!segment.bytes || segment.bytes > (1u << 22) || (segment.bytes & 1) ||
            (segment.address & 1) || segment.bytes - 1 > UINT64_MAX - segment.address ||
            (!address64 &&
             (segment.address > UINT32_MAX || segment.bytes - 1 > UINT32_MAX - segment.address)))
            return false;
        // Alias descriptors would make read results order-dependent. The driver
        // may merge adjacent ranges, but cannot submit overlapping DMA extents.
        for (size_t j = 0; j < i; ++j) {
            const auto& prior = segments[j];
            if (segment.address <= prior.address + prior.bytes - 1 &&
                prior.address <= segment.address + segment.bytes - 1)
                return false;
        }
        bytes += segment.bytes;
    }
    if (bytes != request.bytes)
        return false;
    for (size_t i = 0; i < count; ++i) {
        const auto& segment = segments[i];
        descriptors[i] = {uint32_t(segment.address), uint32_t(segment.address >> 32), 0,
                          segment.bytes - 1};
    }
    candidate.prdt = count ? descriptors : nullptr;
    candidate.entries = count;
    output = candidate;
    return true;
}
}
