// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ahci_protocol.hpp>
#include <assert.h>
#include <stdio.h>
#include <string.h>
using namespace kernel;

void word(uint8_t* data, unsigned n, uint16_t value) {
    data[n * 2] = value;
    data[n * 2 + 1] = value >> 8;
}

int main() {
    static_assert(ahci::port_span(0x3f, 4096) == 6);
    static_assert(ahci::port_span(1u << 28, 4096) == 29);
    static_assert(ahci::port_span(1u << 31, 4096) == 0);
    static_assert(ahci::port_span(1u << 31, 8192) == 32);
    uint8_t data[512]{};
    word(data, 49, 0x300);
    word(data, 83, 0x7400);
    word(data, 102, 0x100);
    // Independent ATA wire fixture: high byte precedes low byte in each word.
    memset(data + 27 * 2, ' ', 40);
    memset(data + 10 * 2, ' ', 20);
    word(data, 27, 0x4142);
    word(data, 28, 0x1b43);
    word(data, 10, 0x3132);
    ahci::Identity disk{};
    assert(ahci::identify(data, sizeof(data), disk));
    assert(disk.geometry.sectors == (1ull << 40));
    assert(!strcmp(disk.model, "AB?C") && !strcmp(disk.serial, "12"));
    assert(disk.geometry.sector_bytes == 512 && disk.flush_ext);
    word(data, 106, 0x5000);
    for (unsigned words = 512; words <= 2048; words *= 2) {
        word(data, 117, words);
        assert(ahci::identify(data, sizeof(data), disk) && disk.geometry.sector_bytes == 2 * words);
    }
    word(data, 117, 0);
    assert(!ahci::identify(data, sizeof(data), disk));
    word(data, 106, 0);
    assert(ahci::identify(data, sizeof(data), disk));
    data[510] = 0xa5;
    uint8_t sum = 0;
    for (auto byte : data)
        sum += byte;
    data[511] = uint8_t(0 - sum);
    assert(ahci::identify(data, sizeof(data), disk));
    data[10] ^= 1;
    assert(!ahci::identify(data, sizeof(data), disk));
    assert(!ahci::identify(nullptr, 512, disk));
    assert(!ahci::identify(data, 511, disk));

    ahci::Command output{};
    ahci::Prdt entries[ahci::max_segments]{};
    ahci::Segment segments[] = {{0x100000000, 512}, {0x2000, 512}};
    block::Request read{block::Operation::read, 0x123456789a, 2, 1024};
    assert(ahci::encode(disk, read, segments, 2, true, output, entries, ahci::max_segments));
    const uint8_t expected[] = {0x27, 0x80, 0x25, 0, 0x9a, 0x78, 0x56, 0x40,
                                0x34, 0x12, 0,    0, 2,    0,    0,    0};
    assert(!memcmp(expected, output.fis, sizeof(expected)));
    assert(output.flags == 5 && output.entries == 2);
    assert(output.prdt[0].high == 1 && output.prdt[0].count == 511);
    auto saved = output;
    assert(!ahci::encode(disk, read, segments, 2, false, output, entries, ahci::max_segments));
    assert(!memcmp(&saved, &output, sizeof(output)));
    segments[0] = {0xffffff00, 512};
    assert(!ahci::encode(disk, read, segments, 2, false, output, entries, ahci::max_segments));
    segments[0] = {UINT64_MAX - 255, 512};
    assert(!ahci::encode(disk, read, segments, 2, true, output, entries, ahci::max_segments));
    segments[0] = {0x2000, 512};
    assert(!ahci::encode(disk, read, segments, 2, true, output, entries, ahci::max_segments));
    segments[0] = {0x1000, 512};
    read.operation = block::Operation::write;
    assert(ahci::encode(disk, read, segments, 2, false, output, entries, ahci::max_segments));
    assert(output.flags == 0x45 && output.fis[2] == 0x35);
    ahci::Segment large[8];
    for (unsigned i = 0; i < 8; ++i)
        large[i] = {uint64_t(i) << 22, 1u << 22};
    assert(ahci::encode(disk, {block::Operation::read, 0, 65536, 65536ull * 512}, large, 8, false,
                        output, entries, ahci::max_segments));
    assert(!output.fis[12] && !output.fis[13]);
    assert(output.prdt[7].count == (1u << 22) - 1);
    assert(ahci::encode(disk, {block::Operation::flush, 0, 0, 0}, nullptr, 0, true, output, entries,
                        ahci::max_segments));
    assert(output.fis[2] == 0xea && !output.entries && output.flags == 5);
    assert(!ahci::encode(disk, {block::Operation::flush, 0, 0, 0}, segments, 1, true, output,
                         entries, ahci::max_segments));
    ahci::Segment scatter[ahci::max_segments];
    for (unsigned i = 0; i < ahci::max_segments; ++i)
        scatter[i] = {0x100000000ull + 4096 * i, 512};
    const block::Request scattered{block::Operation::read, 0, ahci::max_segments,
                                   ahci::max_segments * 512};
    assert(ahci::encode(disk, scattered, scatter, ahci::max_segments, true, output, entries,
                        ahci::max_segments));
    assert(output.entries == 168 && entries[167].low == 4096 * 167);
    assert(!ahci::encode(disk, scattered, scatter, ahci::max_segments, true, output, entries,
                         ahci::max_segments - 1));
    puts("PASS: AHCI identify, exact FIS bytes, DMA extent bounds and flush encoding");
}
