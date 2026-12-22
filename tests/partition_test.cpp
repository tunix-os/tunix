// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "partition_fixture.hpp"

int main(int argc, char** argv) {
    assert(argc == 2);
    assert(checksum(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0xcbf43926);
    Workspace work{};
    Catalog out{};
    for (uint32_t sector : {512u, 1024u, 2048u, 4096u}) {
        for (bool gpt : {false, true}) {
            const auto filename =
                std::string(argv[1]) + (gpt ? "/gpt-" : "/mbr-") + std::to_string(sector) + ".raw";
            std::ifstream file(filename, std::ios::binary);
            assert(file);
            Disk original{{std::istreambuf_iterator<char>(file), {}}, sector};
            if (!gpt)
                put32(original.bytes.data() + 440, 0x76543210);
            assert(discover(original.reader(), work, out) == Error::none);
            assert(out.count == 2 && out.format == (gpt ? Format::gpt : Format::mbr));
            assert(out.mbr_signature == (gpt ? 0u : 0x76543210u));
            assert(out.entries[0].first == (sector == 512 ? 2049 : 65));
            assert(out.entries[0].sectors == 17 && out.entries[1].sectors == 32);
            assert(out.entries[0].number == 1 && out.entries[1].number == 3);
            Extent view{};
            assert(extent(original.reader(), out.entries[0], view) == Error::none);
            uint64_t absolute = 99;
            assert(translate(view, view.bytes - 1, 1, absolute));
            assert(absolute == view.offset + view.bytes - 1);
            assert(translate(view, view.bytes, 0, absolute));
            assert(!translate(view, view.bytes, 1, absolute));
            assert(!translate(view, UINT64_MAX, 2, absolute));
            assert(!translate({UINT64_MAX, 2}, 0, 0, absolute));
            auto invalid = out.entries[0];
            invalid.sectors = UINT64_MAX;
            assert(extent(original.reader(), invalid, view) == Error::range);
            // Failure must leave an existing published catalog intact.
            const auto reads = original.calls;
            Catalog saved{};
            assert(discover(original.reader(), work, saved) == Error::none);
            const auto matches_saved = [&] {
                return out.count == saved.count && out.format == saved.format &&
                       out.mbr_signature == saved.mbr_signature &&
                       !memcmp(saved.disk_guid, out.disk_guid, sizeof(out.disk_guid)) &&
                       !memcmp(saved.entries.data, out.entries.data, out.count * sizeof(Entry));
            };
            auto reject = [&](Disk& d, Error error) {
                d.calls = 0;
                assert(discover(d.reader(), work, out) == error);
                assert(matches_saved());
            };
            Disk d = original;
            for (unsigned fail = 1; fail <= reads; ++fail) {
                d.fail = fail;
                reject(d, Error::io);
            }
            d = original;
            d.bytes[510] = 0;
            reject(d, Error::absent);
            d = original;
            d.bytes[450] = 0x0f;
            reject(d, Error::unsupported);
            if (!gpt) {
                d = original;
                put32(d.bytes.data() + 446 + 2 * 16 + 8, out.entries[0].first);
                reject(d, Error::corrupt);
                d = original;
                put32(d.bytes.data() + 458, UINT32_MAX);
                reject(d, Error::corrupt);
                d = original;
                d.bytes[450] = 0;
                reject(d, Error::corrupt);
                continue;
            }
            d = original;
            const auto backup_start = d.bytes.size() - sector;
            d.bytes.resize(d.bytes.size() + 32 * sector);
            reject(d, Error::corrupt);
            assert(discover(d.reader(), work, out, GeometryPolicy::raw_image) == Error::none);
            assert(matches_saved());
            d.bytes[backup_start + 16] ^= 1;
            assert(discover(d.reader(), work, out, GeometryPolicy::raw_image) == Error::corrupt);
            d = original;
            d.bytes[466] = 0x83; // Hybrid protective + legacy entry.
            reject(d, Error::unsupported);
            d = original;
            d.bytes[sector + 16] ^= 1;
            reject(d, Error::corrupt);
            d = original;
            d.bytes[d.bytes.size() - sector + 16] ^= 1;
            reject(d, Error::corrupt);
            d = original;
            d.bytes[sector * 2 + 56] ^= 1;
            reject(d, Error::corrupt);
            d.bytes[d.bytes.size() - sector - 16384 + 56] ^= 1;
            reject(d, Error::corrupt); // Matching copies still need a valid array CRC.
            d = original;
            put64(d.bytes.data() + d.bytes.size() - sector + 40, 1000);
            fix_header(d, true);
            reject(d, Error::corrupt); // Individually valid headers disagree on usable space.
            d = original;
            put64(d.bytes.data() + sector + 72, UINT64_MAX);
            fix_header(d);
            reject(d, Error::corrupt);
            d = original;
            put32(d.bytes.data() + sector + 80, 129);
            fix_header(d);
            reject(d, Error::corrupt); // Declared table overlaps usable space.
            d = original;
            // Move the third entry to slot 129 in both copies, including the
            // extra partial sector in the reservation but only entries in CRC.
            auto* primary = d.bytes.data() + 2 * sector;
            memcpy(primary + 128 * 128, primary + 2 * 128, 128);
            memset(primary + 2 * 128, 0, 128);
            const uint64_t sectors = d.bytes.size() / sector;
            const uint64_t blocks = 16384 / sector + 1;
            const uint64_t backup_lba = sectors - 1 - blocks;
            memcpy(d.bytes.data() + backup_lba * sector, primary, 129 * 128);
            for (bool backup : {false, true}) {
                auto* header = d.bytes.data() + (backup ? sectors - 1 : 1) * sector;
                put64(header + 40, 2 + blocks);
                put64(header + 48, backup_lba - 1);
                put64(header + 72, backup ? backup_lba : 2);
                put32(header + 80, 129);
                put32(header + 88, checksum(primary, 129 * 128));
                fix_header(d, backup);
            }
            assert(discover(d.reader(), work, out) == Error::none);
            assert(out.count == 2 && out.entries[1].number == 129);
            assert(out.first_data == 2 + blocks && out.end_data == backup_lba);
            for (unsigned i = 0; i < 129; ++i) {
                auto* used = primary + i * 128;
                memset(used, 0, 128);
                used[0] = 1;
                put32(used + 16, i + 1);
                put64(used + 32, 2 + blocks + i);
                put64(used + 40, 2 + blocks + i);
            }
            memcpy(d.bytes.data() + backup_lba * sector, primary, 129 * 128);
            for (bool backup : {false, true}) {
                auto* header = d.bytes.data() + (backup ? sectors - 1 : 1) * sector;
                put32(header + 88, checksum(primary, 129 * 128));
                fix_header(d, backup);
            }
            assert(discover(d.reader(), work, out) == Error::none && out.count == 129);
            assert(discover(original.reader(), work, out) == Error::none);
            d = original;
            put32(d.bytes.data() + sector + 84, 256);
            fix_header(d);
            reject(d, Error::unsupported);
            d = original;
            put64(d.bytes.data() + sector + 32, 1);
            fix_header(d);
            reject(d, Error::corrupt);
            d = original;
            auto* entries = d.bytes.data() + sector * 2;
            put64(entries + 2 * 128 + 32, out.entries[0].first);
            fix_tables(d);
            reject(d, Error::corrupt); // Valid CRCs, overlapping extents.
            d = original;
            entries = d.bytes.data() + sector * 2;
            memcpy(entries + 2 * 128 + 16, entries + 16, 16);
            fix_tables(d);
            reject(d, Error::corrupt); // Duplicate partition identity.
            d = original;
            put64(d.bytes.data() + sector * 2 + 40, UINT64_MAX);
            fix_tables(d);
            reject(d, Error::corrupt);
            d = original;
            d.bytes[sector * 2 + 128 + 16] = 1;
            fix_tables(d);
            reject(d, Error::corrupt); // Nonempty unused entry.
            // Deterministic mutation coverage: publication remains bounded even
            // when a mutation lands in an ignored name/boot-code field.
            uint32_t seed = 17;
            for (unsigned i = 0; i < 500; ++i) {
                d = original;
                seed = seed * 1664525 + 1013904223;
                d.bytes[seed % (sector * 2 + 16384)] ^= uint8_t(1u << (seed % 8));
                const auto result = discover(d.reader(), work, out);
                if (result == Error::none)
                    assert(out.count <= out.entries.size);
                assert(discover(original.reader(), work, out) == Error::none);
            }
        }
    }
    puts(
        "PASS: MBR/GPT checksums, redundant copies, malformed ranges, I/O rollback and bounded views");
}
