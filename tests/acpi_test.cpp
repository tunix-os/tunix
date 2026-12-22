// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi.hpp>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace kernel::acpi;

namespace {
using Bytes = std::vector<uint8_t>;

void put(Bytes& b, size_t offset, uint64_t value, size_t size = 4) {
    for (size_t i = 0; i < size; ++i)
        b.at(offset + i) = value >> (8 * i);
}

void checksum(Bytes& b, size_t field = 9, size_t count = 0) {
    if (!count)
        count = b.size();
    b.at(field) = 0;
    uint8_t sum = 0;
    for (size_t i = 0; i < count; ++i)
        sum += b.at(i);
    b.at(field) = -sum;
}

Bytes table(const char* name, size_t bytes) {
    Bytes result(bytes);
    std::memcpy(result.data(), name, 4);
    put(result, 4, bytes);
    result[8] = 6;
    return result;
}

// Synthetic physical addresses map into host byte vectors. The Reader
// rejects missing/short ranges just as the kernel firmware adapter must.
struct Fixture {
    // Above 4 GiB, deliberately unaligned, and read in small bounded chunks.
    static constexpr uint64_t root_address = 0x100001ff1ull;
    static constexpr uint64_t madt_address = 0x100004ffbull;
    static constexpr uint64_t fadt_address = 0x100008000ull;
    static constexpr uint64_t hpet_address = 0x100009000ull;
    Bytes rsdp = Bytes(36), root = table("XSDT", 60), madt = table("APIC", 44);
    Bytes fadt = table("FACP", 244), hpet = table("HPET", 56);
    static constexpr uint64_t io_address = 0x10000b000ull;
    Bytes io;
    bool deny = false;
    size_t reads = 0;

    Fixture() {
        std::memcpy(rsdp.data(), "RSD PTR ", 8);
        rsdp[15] = 2;
        put(rsdp, 20, 36);
        put(rsdp, 24, root_address, 8);
        put(root, 36, madt_address, 8);
        put(root, 44, fadt_address, 8);
        put(root, 52, hpet_address, 8);
        put(madt, 36, 0xfee00000);
        put(madt, 40, 1);
        add({0, 8, 7, 3, 1, 0, 0, 0});
        add({9, 16, 0, 0, 0, 1, 0, 0, 2, 0, 0, 0, 9, 0, 0, 0}); // Sparse APIC 256, UID 9.
        add({1, 12, 2, 0, 0, 0, 0xc0, 0xfe, 24, 0, 0, 0});
        add({2, 10, 0, 0, 2, 0, 0, 0, 15, 0});
        add({4, 6, 255, 0, 0, 1});
        add({3, 8, 5, 0, 26, 0, 0, 0});
        add({10, 12, 15, 0, 9, 0, 0, 0, 0, 0, 0, 0});
        add({5, 12, 0, 0, 0, 0, 0xe0, 0xfe, 1, 0, 0, 0}); // 64-bit LAPIC override.
        add({0xfe, 3, 0});                                // Unknown records skipped by length.
        put(fadt, 76, 0x408);
        fadt[91] = 4;
        put(fadt, 112, 1u << 8);
        put(fadt, 109, 3, 2);
        fadt[208] = 1;
        fadt[209] = 32;
        fadt[211] = 3;
        put(fadt, 212, 0x508, 8);
        put(hpet, 36, 0x8086a201);
        put(hpet, 44, 0xfed00000, 8);
        put(hpet, 53, 128, 2);
        seal();
    }

    void add(std::initializer_list<uint8_t> record) {
        madt.insert(madt.end(), record);
    }

    void seal() {
        put(madt, 4, madt.size());
        checksum(root);
        if (!io.empty()) {
            checksum(io);
        }
        checksum(madt);
        checksum(fadt);
        checksum(hpet);
        checksum(rsdp, 8, 20);
        checksum(rsdp, 32);
    }

    static bool read(void* context, uint64_t address, void* dst, size_t size) {
        auto& self = *static_cast<Fixture*>(context);
        assert(size && size <= 256);
        ++self.reads;
        if (self.deny)
            return false;
        const uint64_t addresses[] = {root_address, madt_address, fadt_address, hpet_address,
                                      io_address};
        const Bytes* tables[] = {&self.root, &self.madt, &self.fadt, &self.hpet, &self.io};
        for (unsigned i = 0; i < 5; ++i) {
            if (address < addresses[i])
                continue;
            const auto offset = address - addresses[i];
            if (offset <= tables[i]->size() && size <= tables[i]->size() - offset) {
                std::memcpy(dst, tables[i]->data() + offset, size);
                return true;
            }
        }
        return false;
    }

    Error parse(Platform& p) {
        return discover({rsdp.data(), rsdp.size()}, {this, read}, p);
    }
};

void good_tables() {
    Platform p;
    Fixture f;
    std::memcpy(f.root.data() + 10, "TUNIX ", 6);
    std::memcpy(f.root.data() + 16, "TEST\x1b ID", 8);
    f.seal();
    assert(f.parse(p) == Error::none);
    assert(p.rsdp_revision == 2 && std::strcmp(p.oem_id, "TUNIX ") == 0);
    assert(std::strcmp(p.oem_table_id, "TEST? ID") == 0);
    assert(p.used_xsdt && p.legacy_pic && p.local_apic_address == 0x1fee00000ull);
    assert(p.processor_count == 2 && p.processors[0].enabled && !p.processors[1].enabled);
    assert(p.processors[1].apic_id == 256 && p.processors[1].uid == 9 &&
           p.processors[1].online_capable);
    assert(p.io_apic_count == 1 && p.io_apics[0].base.value == 24);
    assert(p.override_count == 1 && p.overrides[0].source == 0 && p.overrides[0].gsi.value == 2);
    assert(p.nmi_count == 3 && p.nmis[0].all_processors && p.nmis[0].lint == 1);
    assert(!p.nmis[1].local && p.nmis[1].gsi.value == 26 && p.nmis[2].uid == 9);
    assert(p.pm_timer.address == 0x508 && p.pm_timer_32bit && p.boot_architecture == 3);
    assert(p.hpet_count == 1 && p.hpets[0].minimum_tick == 128);
    put(f.fadt, 36, 0x200000);
    put(f.fadt, 132, 0x120000000ull, 8);
    f.seal();
    assert(f.parse(p) == Error::none && p.facs_address == 0x200000);
    put(f.fadt, 36, 0);
    f.seal();
    assert(f.parse(p) == Error::none && p.facs_address == 0x120000000ull);
    // Extended fields absent: legacy PM timer remains valid.
    f.fadt.resize(116);
    put(f.fadt, 4, 116);
    f.seal();
    assert(f.parse(p) == Error::none && p.pm_timer.address == 0x408 && !p.facs_address);
    put(f.fadt, 112, 1u << 20);
    f.seal();
    assert(f.parse(p) == Error::none && !p.pm_timer.address);
}

// Exercise the actual RSDP/root dispatch, not only individual table decoders.
void io_tables() {
    Platform p;
    Fixture f;
    f.io = table("MCFG", 60);
    f.io[8] = 1;
    put(f.io, 44, 0xb0000000, 8);
    f.io[55] = 255;
    put(f.root, 52, Fixture::io_address, 8);
    f.seal();
    assert(f.parse(p) == Error::none && p.io.ecam_count == 1);
    assert(p.io.ecam[0].base == 0xb0000000 && !p.io.dmar.length && !p.io.ivrs.length);
    const auto one_segment = f.io;
    f.io.resize(44 + 33 * 16);
    put(f.io, 4, f.io.size());
    for (size_t i = 0; i < 33; ++i) {
        put(f.io, 44 + 16 * i, 0x100000000ull + (i << 20), 8);
        put(f.io, 52 + 16 * i, i, 2);
        f.io[55 + 16 * i] = 0;
    }
    f.seal();
    assert(f.parse(p) == Error::none && p.io.ecam_count == 33 && p.io.ecam[32].segment == 32);
    f.io = one_segment;
    put(f.root, 44, Fixture::io_address, 8);
    f.seal();
    assert(f.parse(p) == Error::duplicate && !p.io.ecam_count && !p.io.mcfg.length);
    put(f.root, 44, Fixture::fadt_address, 8);
    f.io[55] = 0;
    f.io[54] = 1;
    f.seal();
    assert(f.parse(p) == Error::malformed && !p.io.ecam_count && !p.processor_count);
    f.io = table("DMAR", 64);
    f.io[8] = 1;
    f.io[36] = 47;
    put(f.io, 50, 16, 2);
    put(f.io, 56, 0xfed90000, 8);
    f.seal();
    assert(f.parse(p) == Error::none && p.io.dmar.count == 1 && !p.io.mcfg.length);
    f.io = table("IVRS", 72);
    f.io[8] = 1;
    f.io[48] = 0x10;
    put(f.io, 50, 24, 2);
    put(f.io, 56, 0xfed80000, 8);
    f.seal();
    assert(f.parse(p) == Error::none && p.io.ivrs.count == 1 && !p.io.dmar.length);
    f.io[9]++;
    assert(f.parse(p) == Error::checksum && !p.io.ivrs.length && !p.processor_count);
}

// Mutate one firmware contract at a time, recomputing checksums where
// needed so structural failures are not accidentally masked by checksum errors.
void bad_tables() {
    Platform p;
    auto reject = [&](Fixture& f, Error expected) {
        assert(f.parse(p) == expected);
        assert(!p.processor_count && !p.local_apic_address && !p.has_fadt && !p.hpet_count);
    };
    Fixture f;
    f.rsdp[8]++;
    reject(f, Error::checksum);
    f = Fixture();
    f.rsdp[32]++;
    reject(f, Error::checksum);
    f = Fixture();
    f.root[9]++;
    reject(f, Error::checksum);
    f = Fixture();
    f.madt[9]++;
    reject(f, Error::checksum);
    f = Fixture();
    f.deny = true;
    reject(f, Error::inaccessible);
    f = Fixture();
    put(f.root, 36, UINT64_MAX - 8, 8);
    f.seal();
    reject(f, Error::malformed);
    f = Fixture();
    put(f.madt, 4, 35);
    reject(f, Error::malformed);
    f = Fixture();
    put(f.madt, 4, 256 * 1024 + 1);
    reject(f, Error::inaccessible);
    f = Fixture();
    f.madt[45] = 0;
    f.seal();
    reject(f, Error::malformed);
    f = Fixture();
    f.madt[45] = 255;
    f.seal();
    reject(f, Error::malformed);
    f = Fixture();
    f.add({0, 8, 8, 3, 1, 0, 0, 0});
    f.seal();
    reject(f, Error::duplicate);
    f = Fixture();
    for (unsigned uid = 20; uid < 48; ++uid)
        f.add({0, 8, uint8_t(uid), 0xff, 0, 0, 0, 0});
    f.add({9, 16, 0, 0, 255, 255, 255, 255, 0, 0, 0, 0, 100, 0, 0, 0});
    f.add({9, 16, 0, 0, 255, 255, 255, 255, 0, 0, 0, 0, 101, 0, 0, 0});
    f.seal();
    assert(f.parse(p) == Error::none && p.processor_count == 2);
    f = Fixture();
    f.add({2, 10, 0, 0, 3, 0, 0, 0, 0, 0});
    f.seal();
    reject(f, Error::duplicate);
    f = Fixture();
    f.add({4, 6, 1, 2, 0, 1});
    f.seal();
    reject(f, Error::malformed);
    f = Fixture();
    f.add({4, 6, 1, 0, 0, 2});
    f.seal();
    reject(f, Error::malformed);
    f = Fixture();
    f.fadt[210] = 1;
    f.seal();
    reject(f, Error::malformed);
    f = Fixture();
    f.hpet[40] = 1;
    f.seal();
    reject(f, Error::malformed);
    f = Fixture();
    put(f.root, 44, Fixture::madt_address, 8);
    f.seal();
    reject(f, Error::duplicate);
    f = Fixture();
    std::memcpy(f.madt.data(), "TEST", 4);
    f.seal();
    reject(f, Error::missing_madt);
    f = Fixture();
    for (unsigned i = 0; i < 65; ++i)
        f.add({4, 6, 1, 0, 0, 1});
    f.seal();
    assert(f.parse(p) == Error::none && p.nmi_count > 64);
    f = Fixture();
    for (unsigned i = 0; i < 257; ++i) {
        const auto offset = f.madt.size();
        f.add({9, 16, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0});
        put(f.madt, offset + 4, 0x1000 + i);
        put(f.madt, offset + 12, 0x2000 + i);
    }
    f.seal();
    assert(f.parse(p) == Error::none && p.processor_count == 259);
    f = Fixture();
    for (unsigned i = 0; i < 33; ++i) {
        const auto offset = f.madt.size();
        f.add({1, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
        f.madt[offset + 2] = 10 + i;
        put(f.madt, offset + 4, 0xfec01000 + 4096 * i);
        put(f.madt, offset + 8, 64 + 24 * i);
    }
    f.seal();
    assert(f.parse(p) == Error::none && p.io_apic_count == 34);
    f = Fixture();
    f.io = table("TEST", 256 * 1024 + 1);
    put(f.root, 52, Fixture::io_address, 8);
    f.seal();
    assert(f.parse(p) == Error::none);
    f = Fixture();
    f.root.resize(36 + 257 * 8);
    // Put the required MADT last so success proves the entire root was visited.
    auto opaque = table("TEST", 36);
    checksum(opaque);
    for (size_t i = 0; i < 254; ++i) {
        put(f.root, 36 + i * 8, Fixture::io_address + f.io.size(), 8);
        f.io.insert(f.io.end(), opaque.begin(), opaque.end());
    }
    put(f.root, 36 + 254 * 8, Fixture::fadt_address, 8);
    put(f.root, 36 + 255 * 8, Fixture::hpet_address, 8);
    put(f.root, 36 + 256 * 8, Fixture::madt_address, 8);
    put(f.root, 4, f.root.size());
    f.seal();
    assert(f.parse(p) == Error::none && p.processor_count == 2);
    f = Fixture();
    f.root.push_back(0);
    put(f.root, 4, f.root.size());
    f.seal();
    reject(f, Error::malformed);
    f = Fixture();
    put(f.rsdp, 20, 35);
    f.seal();
    reject(f, Error::malformed);
    f = Fixture();
    f.rsdp.resize(4097);
    put(f.rsdp, 20, f.rsdp.size());
    f.seal();
    assert(f.parse(p) == Error::none);
    f = Fixture();
    for (size_t size = 0; size < 36; ++size) {
        const auto error = discover({f.rsdp.data(), size}, {&f, Fixture::read}, p);
        assert(error != Error::none && !p.processor_count);
    }
    assert(discover({}, {&f, Fixture::read}, p) == Error::no_rsdp);
    // Checksum-correct truncated records must not escape table bounds.
    for (size_t size = 44; size < f.madt.size(); ++size) {
        auto truncated = f;
        truncated.madt.resize(size);
        truncated.seal();
        const auto result = truncated.parse(p);
        assert(result == Error::none || result == Error::malformed);
    }
}

void rsdt() {
    // Separate small address-space fixture exercises ACPI 1.0 RSDT decoding.
    Bytes rsdp(20), root = table("RSDT", 40), madt = table("APIC", 52);
    std::memcpy(rsdp.data(), "RSD PTR ", 8);
    put(rsdp, 16, 0x1000);
    put(root, 36, 0x2000);
    put(madt, 36, 0xfee00000);
    madt[44] = 0;
    madt[45] = 8;
    madt[47] = 2;
    madt[48] = 1;
    checksum(rsdp, 8);
    checksum(root);
    checksum(madt);
    Bytes* tables[] = {&root, &madt};
    Reader reader{tables, [](void* ctx, uint64_t pa, void* out, size_t n) {
                      auto** t = static_cast<Bytes**>(ctx);
                      const auto i = pa / 4096;
                      const auto offset = pa % 4096;
                      if (i < 1 || i > 2 || offset > t[i - 1]->size() ||
                          n > t[i - 1]->size() - offset)
                          return false;
                      std::memcpy(out, t[i - 1]->data() + offset, n);
                      return true;
                  }};
    Platform p;
    assert(discover({rsdp.data(), rsdp.size()}, reader, p) == Error::none);
    assert(!p.used_xsdt && p.processor_count == 1 && p.processors[0].apic_id == 2);
}

void wide_interrupt_overrides() {
    Platform p;
    Fixture f;
    for (unsigned i = 1; i <= 20; ++i)
        f.add({2, 10, 0, uint8_t(i), uint8_t(i + 50), 0, 0, 0, 15, 0});
    put(f.fadt, 46, 18, 2);
    f.seal();
    assert(f.parse(p) == Error::none && p.override_count == 21 && p.sci_interrupt == 18);
    assert(p.interrupt_override(0)->gsi.value == 2);
    assert(p.interrupt_override(15)->gsi.value == 65);
    assert(p.interrupt_override(18)->gsi.value == 68);
    assert(!p.interrupt_override(19)); // Unrelated nonlegacy interrupts are GSIs.
    put(f.fadt, 46, 255, 2);
    f.add({2, 10, 0, 255, 0x34, 0x12, 0, 0, 0, 0});
    f.seal();
    assert(f.parse(p) == Error::none && p.interrupt_override(255)->gsi.value == 0x1234);
    f.add({2, 10, 0, 255, 0x12, 0x34, 0, 0, 0, 0});
    f.seal();
    assert(f.parse(p) == Error::duplicate && !p.override_count);
}
}

int main() {
    good_tables();
    io_tables();
    bad_tables();
    rsdt();
    wide_interrupt_overrides();
    std::puts("PASS: ACPI discovery, sparse topology, timer metadata and malformed firmware");
}
