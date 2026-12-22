// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/partition.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
using namespace kernel::partition;

struct Disk {
    std::vector<uint8_t> bytes;
    uint32_t sector;
    unsigned calls = 0, fail = 0;

    Reader reader() {
        return {this, bytes.size() / sector, sector,
                [](void* p, uint64_t offset, void* output, size_t count) {
                    auto& d = *static_cast<Disk*>(p);
                    ++d.calls;
                    assert(offset <= d.bytes.size() && count <= d.bytes.size() - offset);
                    if (d.fail && d.calls == d.fail)
                        return false;
                    memcpy(output, d.bytes.data() + offset, count);
                    return true;
                }};
    }
};

inline void put32(uint8_t* p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        p[i] = value >> (i * 8);
}

inline void put64(uint8_t* p, uint64_t value) {
    put32(p, value);
    put32(p + 4, value >> 32);
}

inline uint32_t checksum(const uint8_t* p, size_t bytes) {
    // Test-side table implementation; valid inputs originate in Python/zlib.
    uint32_t table[256];
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (unsigned bit = 0; bit < 8; ++bit)
            c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1;
        table[i] = c;
    }
    uint32_t c = UINT32_MAX;
    for (size_t i = 0; i < bytes; ++i)
        c = table[(c ^ p[i]) & 255] ^ (c >> 8);
    return ~c;
}

inline void fix_header(Disk& d, bool backup = false) {
    auto* p = d.bytes.data() + (backup ? d.bytes.size() - d.sector : d.sector);
    put32(p + 16, 0);
    put32(p + 16, checksum(p, 92));
}

inline void fix_tables(Disk& d) {
    auto* primary = d.bytes.data() + 2 * d.sector;
    auto* backup = d.bytes.data() + d.bytes.size() - d.sector - 16384;
    memcpy(backup, primary, 16384);
    put32(d.bytes.data() + d.sector + 88, checksum(primary, 16384));
    put32(d.bytes.data() + d.bytes.size() - d.sector + 88, checksum(primary, 16384));
    fix_header(d);
    fix_header(d, true);
}
