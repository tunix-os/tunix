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

void put32(uint8_t* p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        p[i] = value >> (i * 8);
}

void put64(uint8_t* p, uint64_t value) {
    put32(p, value);
    put32(p + 4, value >> 32);
}

uint32_t checksum(const uint8_t* p, size_t bytes) {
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

void fix_header(Disk& d, bool backup = false) {
    auto* p = d.bytes.data() + (backup ? d.bytes.size() - d.sector : d.sector);
    put32(p + 16, 0);
    put32(p + 16, checksum(p, 92));
}

void fix_tables(Disk& d) {
    auto* primary = d.bytes.data() + 2 * d.sector;
    auto* backup = d.bytes.data() + d.bytes.size() - d.sector - 16384;
    memcpy(backup, primary, 16384);
    put32(d.bytes.data() + d.sector + 88, checksum(primary, 16384));
    put32(d.bytes.data() + d.bytes.size() - d.sector + 88, checksum(primary, 16384));
    fix_header(d);
    fix_header(d, true);
}

int main(int argc, char** argv) {
    assert(argc == 2);
    assert(checksum(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0xcbf43926);
    Workspace work{};
    Catalog out{};
    for (uint32_t sector : {512u, 4096u}) {
        for (bool gpt : {false, true}) {
            const auto filename =
                std::string(argv[1]) + (gpt ? "/gpt-" : "/mbr-") + std::to_string(sector) + ".raw";
            std::ifstream file(filename, std::ios::binary);
            assert(file);
            Disk original{{std::istreambuf_iterator<char>(file), {}}, sector};
            assert(discover(original.reader(), work, out) == Error::none);
            assert(out.count == 2 && out.format == (gpt ? Format::gpt : Format::mbr));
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
            const Catalog saved = out;
            auto reject = [&](Disk& d, Error error) {
                d.calls = 0;
                assert(discover(d.reader(), work, out) == error);
                assert(!memcmp(&saved, &out, sizeof(out)));
            };
            Disk d = original;
            for (unsigned fail = 1; fail <= original.calls; ++fail) {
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
            put32(d.bytes.data() + sector + 80, capacity + 1);
            fix_header(d);
            reject(d, Error::unsupported);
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
                    assert(out.count <= capacity);
                out = saved;
            }
        }
    }
    puts(
        "PASS: MBR/GPT checksums, redundant copies, malformed ranges, I/O rollback and bounded views");
}
