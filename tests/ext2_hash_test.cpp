// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2_htree.hpp>
#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
using namespace kernel::ext2::htree;

int main() {
    uint8_t blocks[5][1024]{};
    auto* root = blocks[0];
    p32(root, 2);
    p16(root + 4, 12);
    root[6] = 1;
    root[8] = '.';
    p32(root + 12, 2);
    p16(root + 16, 1012);
    root[18] = 2;
    root[20] = root[21] = '.';
    root[28] = 1;
    root[29] = 8;
    root[30] = 1;
    p16(root + 32, 124);
    p16(root + 34, 2);
    p32(root + 36, 1);
    p32(root + 40, 0x10001);
    p32(root + 44, 2);
    for (unsigned i = 1; i <= 2; ++i) {
        p16(blocks[i] + 4, 1024);
        p16(blocks[i] + 8, 127);
        p16(blocks[i] + 10, 1);
        p32(blocks[i] + 12, i + 2);
    }
    Reader reader{blocks, [](void* p, uint32_t block, uint8_t* out) -> long {
                      assert(block < 5);
                      memcpy(out, static_cast<uint8_t (*)[1024]>(p)[block], 1024);
                      return 0;
                  }};
    Cursor cursor;
    assert(!cursor.open(reader, 1024, 5, 2, false));
    assert(!cursor.seek(0x10000));
    assert(cursor.block() == 3 && cursor.next() == 1 && cursor.block() == 4 &&
           cursor.key() == 0x10001);
    assert(!cursor.next());
    // Dot entries may omit filetype, but cannot claim to be regular files.
    for (unsigned offset : {7u, 19u}) {
        root[offset] = 1;
        assert(cursor.open(reader, 1024, 5, 2, false) < 0);
        root[offset] = 2;
        assert(!cursor.open(reader, 1024, 5, 2, false));
        root[offset] = 0;
    }
    p16(root + 34, 125);
    assert(cursor.open(reader, 1024, 5, 2, false) < 0);
    p16(root + 34, 2);
    root[30] = 2;
    assert(cursor.open(reader, 1024, 5, 2, false) < 0);
    root[30] = 1;
    p32(blocks[2] + 12, 0);
    assert(!cursor.open(reader, 1024, 5, 2, false));
    assert(!cursor.first());
    assert(cursor.next() < 0);
    unsigned version;
    std::string seed_hex, name_hex, expected_hex;
    while (std::cin >> version >> seed_hex >> name_hex >> expected_hex) {
        assert(seed_hex.size() == 32 && name_hex.size() % 2 == 0);
        uint8_t seed_bytes[16];
        uint32_t seed[4];
        std::string name;
        for (unsigned i = 0; i < 16; ++i)
            seed_bytes[i] = std::stoul(seed_hex.substr(i * 2, 2), nullptr, 16);
        for (unsigned i = 0; i < 4; ++i)
            seed[i] = u32(seed_bytes + i * 4);
        for (unsigned i = 0; i < name_hex.size(); i += 2)
            name += char(std::stoul(name_hex.substr(i, 2), nullptr, 16));
        uint32_t value;
        assert(hash(name.data(), name.size(), seed, version, value));
        if (value != std::stoul(expected_hex, nullptr, 16)) {
            std::cerr << "hash mismatch " << version << " " << name_hex << "\n";
            return 1;
        }
    }
    puts("PASS: FreeBSD-derived hashes match e2fsprogs; collision traversal crosses index nodes");
}
