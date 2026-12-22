// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi.hpp>
#include <kernel/pci.hpp>
#include <array>
#include <cassert>
#include <cstdio>
#include <map>
#include <vector>

using namespace kernel;
using Bytes = std::vector<uint8_t>;

static void put(Bytes& bytes, size_t offset, uint64_t value, unsigned width) {
    assert(offset + width <= bytes.size());
    for (unsigned i = 0; i < width; ++i) {
        bytes[offset + i] = value >> (8 * i);
    }
}

static void checksum(Bytes& bytes) {
    put(bytes, 4, bytes.size(), 4);
    bytes[9] = 0;
    uint8_t sum = 0;
    for (auto b : bytes) {
        sum += b;
    }
    bytes[9] = -sum;
}

static Bytes table(const char* name, size_t length) {
    Bytes result(length);
    for (unsigned i = 0; i < 4; ++i) {
        result[i] = name[i];
    }
    result[8] = 1;
    return result;
}

struct Firmware {
    static constexpr uint64_t base = 0x100000057ull;
    Bytes bytes;
    bool fail = false;

    static bool copy(void* context, uint64_t address, void* dst, size_t size) {
        auto& self = *static_cast<Firmware*>(context);
        assert(size && size <= 256);
        if (self.fail || address < base || address - base > self.bytes.size() ||
            size > self.bytes.size() - (address - base)) {
            return false;
        }
        auto* out = static_cast<uint8_t*>(dst);
        for (size_t i = 0; i < size; ++i) {
            out[i] = self.bytes[address - base + i];
        }
        return true;
    }
};

static acpi::IoTable parsed;

static acpi::Error parse(Bytes bytes, acpi::IoKind kind, bool fix = true) {
    if (fix) {
        checksum(bytes);
    }
    Firmware firmware{bytes};
    const auto e = acpi::read_io_table({&firmware, Firmware::copy}, Firmware::base, kind, parsed);
    if (e != acpi::Error::none) {
        assert(parsed.length == 0 && parsed.count == 0 && !parsed.understood);
    }
    return e;
}

static void firmware_tests() {
    using acpi::Error;
    using acpi::IoKind;
    auto mcfg = table("MCFG", 60);
    put(mcfg, 44, 0x100000000ull, 8);
    put(mcfg, 52, 7, 2);
    mcfg[54] = 32;
    mcfg[55] = 63;
    assert(parse(mcfg, IoKind::mcfg) == Error::none);
    acpi::Ecam entries[32]{};
    size_t count = 99;
    assert(acpi::decode_ecam(parsed, entries, 32, count) == Error::none && count == 1);
    uint64_t physical = 0;
    assert(pci::ecam_address(entries[0], {7, 33, 3, 2}, 0xffc, 4, physical));
    assert(physical == 0x10211affcull);
    assert(!pci::ecam_address(entries[0], {7, 31, 0, 0}, 0, 4, physical));
    assert(!pci::ecam_address(entries[0], {0, 33, 0, 0}, 0, 4, physical));
    assert(!pci::ecam_address(entries[0], {7, 33, 32, 0}, 0, 4, physical));
    assert(!pci::ecam_address(entries[0], {7, 33, 0, 8}, 0, 4, physical));
    assert(!pci::ecam_address(entries[0], {7, 33, 0, 0}, 4095, 2, physical));
    auto overlap = mcfg;
    overlap.insert(overlap.end(), mcfg.begin() + 44, mcfg.end());
    assert(parse(overlap, IoKind::mcfg) == Error::none);
    assert(acpi::decode_ecam(parsed, entries, 32, count) == Error::duplicate && count == 0);
    put(overlap, 68, 8, 2); // Different segments still cannot alias physical ECAM.
    assert(parse(overlap, IoKind::mcfg) == Error::none);
    assert(acpi::decode_ecam(parsed, entries, 32, count) == Error::duplicate);
    auto bad = mcfg;
    put(bad, 44, 0xfffffffffff00000ull, 8);
    assert(parse(bad, IoKind::mcfg) == Error::none);
    assert(acpi::decode_ecam(parsed, entries, 32, count) == Error::malformed && count == 0);
    bad = mcfg;
    bad[54] = 64;
    assert(parse(bad, IoKind::mcfg) == Error::none);
    assert(acpi::decode_ecam(parsed, entries, 32, count) == Error::malformed);
    bad = mcfg;
    bad[56] = 1;
    assert(parse(bad, IoKind::mcfg) == Error::none);
    assert(acpi::decode_ecam(parsed, entries, 32, count) == Error::malformed);

    auto dmar = table("DMAR", 72);
    dmar[36] = 47;
    put(dmar, 50, 24, 2); // DRHD plus one endpoint scope.
    put(dmar, 56, 0xfed90000, 8);
    dmar[64] = 1;
    dmar[65] = 8;
    dmar[70] = 2;
    assert(parse(dmar, IoKind::dmar) == Error::none && parsed.count == 1);
    bad = dmar;
    bad[8] = 2;
    assert(parse(bad, IoKind::dmar) == Error::none && parsed.understood);
    bad[48] = 255;
    assert(parse(bad, IoKind::dmar) == Error::none && !parsed.understood);
    bad = dmar;
    bad[8] = 3;
    assert(parse(bad, IoKind::dmar) == Error::none && !parsed.understood);
    bad = dmar;
    bad[65] = 0;
    assert(parse(bad, IoKind::dmar) == Error::malformed);
    bad = dmar;
    bad[71] = 8;
    assert(parse(bad, IoKind::dmar) == Error::malformed);
    bad = dmar;
    bad.insert(bad.end(), dmar.begin() + 64, dmar.end());
    put(bad, 50, 32, 2);
    assert(parse(bad, IoKind::dmar) == Error::duplicate);
    bad = dmar;
    bad[48] = 255;
    assert(parse(bad, IoKind::dmar) == Error::none && !parsed.understood);
    bad = dmar;
    bad.insert(bad.end(), dmar.begin() + 48, dmar.end());
    assert(parse(bad, IoKind::dmar) == Error::duplicate);
    auto rmrr = table("DMAR", 72);
    rmrr[36] = 47;
    put(rmrr, 48, 1, 2);
    put(rmrr, 50, 24, 2);
    put(rmrr, 56, 0x100000, 8);
    put(rmrr, 64, 0x101fff, 8);
    assert(parse(rmrr, IoKind::dmar) == Error::none);
    put(rmrr, 64, UINT64_MAX, 8);
    assert(parse(rmrr, IoKind::dmar) == Error::malformed);

    auto ivrs = table("IVRS", 48 + 32 + 48);
    ivrs[48] = 0x10;
    put(ivrs, 50, 32, 2);
    put(ivrs, 56, 0xfed80000, 8);
    ivrs[72] = 3;
    put(ivrs, 73, 0x100, 2);
    ivrs[76] = 4;
    put(ivrs, 77, 0x1ff, 2);
    ivrs[80] = 0x11; // Same unit, alternative extended format is legal.
    put(ivrs, 82, 48, 2);
    put(ivrs, 88, 0xfed80000, 8);
    ivrs[120] = 0x48;
    ivrs[127] = 1;
    assert(parse(ivrs, IoKind::ivrs) == Error::none && parsed.count == 2);
    bad = ivrs;
    bad.insert(bad.end(), ivrs.begin() + 48, ivrs.begin() + 80);
    assert(parse(bad, IoKind::ivrs) == Error::duplicate);
    bad = ivrs;
    put(bad, 77, 0xff, 2);
    assert(parse(bad, IoKind::ivrs) == Error::malformed);
    bad = ivrs;
    bad[76] = 2;
    assert(parse(bad, IoKind::ivrs) == Error::malformed);
    bad = ivrs;
    bad[120] = 0x80; // Unknown variable length: preserve, never guess its stride.
    assert(parse(bad, IoKind::ivrs) == Error::none && !parsed.understood);
    auto hid = table("IVRS", 48 + 40 + 25);
    hid[8] = 2;
    hid[48] = 0x40;
    put(hid, 50, 65, 2);
    put(hid, 56, 0xfed80000, 8);
    hid[88] = 0xf0;
    hid[108] = 2;
    hid[109] = 3;
    assert(parse(hid, IoKind::ivrs) == Error::none);
    hid[109] = 4;
    assert(parse(hid, IoKind::ivrs) == Error::malformed);
    auto ivmd = table("IVRS", 80);
    ivmd[48] = 0x22;
    put(ivmd, 50, 32, 2);
    put(ivmd, 52, 0x100, 2);
    put(ivmd, 54, 0x1ff, 2);
    put(ivmd, 64, 0x100000, 8);
    put(ivmd, 72, 4096, 8);
    assert(parse(ivmd, IoKind::ivrs) == Error::none);
    put(ivmd, 64, 0, 8);
    put(ivmd, 72, 4095, 8); // Byte extent: D3 must round outward with checked arithmetic.
    assert(parse(ivmd, IoKind::ivrs) == Error::none);
    put(ivmd, 64, 1, 8);
    put(ivmd, 72, UINT64_MAX, 8);
    assert(parse(ivmd, IoKind::ivrs) == Error::malformed);

    // Every truncation of valid records must fail cleanly (except complete
    // empty tables or a complete IVHD prefix), with bounded physical reads.
    for (auto pair : {std::pair{dmar, IoKind::dmar}, std::pair{ivrs, IoKind::ivrs}}) {
        for (size_t n = 36; n < pair.first.size(); ++n) {
            auto cut = pair.first;
            cut.resize(n);
            const auto e = parse(cut, pair.second);
            assert(e != Error::none || n == 48 || (pair.second == IoKind::ivrs && n == 80));
        }
        auto corrupt = pair.first;
        checksum(corrupt);
        corrupt.back() ^= 1;
        assert(parse(corrupt, pair.second, false) == Error::checksum);
    }
    Firmware short_read{dmar};
    checksum(short_read.bytes);
    short_read.bytes.pop_back();
    assert(acpi::read_io_table({&short_read, Firmware::copy}, Firmware::base, IoKind::dmar,
                               parsed) == Error::inaccessible);
    assert(!parsed.length && !parsed.count);
    short_read.fail = true;
    assert(acpi::read_io_table({&short_read, Firmware::copy}, Firmware::base, IoKind::dmar,
                               parsed) == Error::inaccessible);
    assert(!parsed.length);
    assert(acpi::read_io_table({&short_read, Firmware::copy}, UINT64_MAX - 10, IoKind::dmar,
                               parsed) == Error::malformed);
    auto excessive = table("DMAR", 48 + 129 * 4);
    excessive[36] = 47;
    for (size_t pos = 48; pos < excessive.size(); pos += 4) {
        put(excessive, pos, 255, 2);
        put(excessive, pos + 2, 4, 2);
    }
    assert(parse(excessive, IoKind::dmar) == Error::none && parsed.count == 129);
    auto large = table("DMAR", 48 + 65532 + 4);
    large[36] = 47;
    put(large, 48, 255, 2);
    put(large, 50, 65532, 2);
    put(large, 65580, 255, 2);
    put(large, 65582, 4, 2);
    assert(parse(large, IoKind::dmar) == Error::none && parsed.count == 2);
    assert(parsed.records[1].offset == 65580);
}

struct Fabric {
    std::map<uint32_t, Bytes> functions;
    bool fail = false;
    size_t reads = 0;
    int fail_segment = -1;

    static uint32_t key(pci::Address a) {
        return uint32_t(a.segment) << 16 | uint32_t(a.bus) << 8 | a.device << 3 | a.function;
    }

    Bytes& add(uint8_t bus, uint8_t device, uint8_t fn, uint8_t header = 0, uint16_t segment = 0) {
        auto& c = functions[key({segment, bus, device, fn})];
        c.resize(4096);
        put(c, 0, 0x12348086, 4);
        c[0xe] = header;
        return c;
    }

    void bridge(uint8_t bus, uint8_t device, uint8_t secondary, uint8_t last,
                uint16_t segment = 0) {
        auto& c = add(bus, device, 0, 1, segment);
        put(c, 8, 0x06040000, 4);
        put(c, 0x18, bus | secondary << 8 | last << 16, 4);
    }

    static bool read(void* ctx, pci::Address a, uint16_t offset, unsigned width, uint32_t& value) {
        auto& self = *static_cast<Fabric*>(ctx);
        assert(pci::valid_access(a, offset, width, 4096));
        assert(++self.reads < 1000000); // No parser walk can spin indefinitely.
        if (self.fail || a.segment == self.fail_segment) {
            return false;
        }
        const auto it = self.functions.find(key(a));
        value = 0;
        if (it == self.functions.end()) {
            value = UINT32_MAX;
            return true;
        }
        for (unsigned i = 0; i < width; ++i) {
            value |= uint32_t(it->second[offset + i]) << (8 * i);
        }
        return true;
    }
};

static pci::Inventory inventory;

static pci::Error scan(Fabric& f, unsigned bytes = 4096) {
    const pci::Root root{0, 0, 255};
    const auto before = f.functions;
    f.reads = 0;
    const auto e = pci::discover({&f, Fabric::read, uint16_t(bytes)}, &root, 1, inventory);
    assert(before == f.functions); // Production scanner is read-only, including failures.
    if (e != pci::Error::none) {
        assert(inventory.count == 0);
    }
    return e;
}

static void pci_tests() {
    using pci::Error;
    pci::Function function{};
    uint64_t address = 0;
    function.bars[0] = 0x8000000c;
    function.bars[1] = 2;
    function.bars[2] = 0x94000000;
    assert(pci::assigned_memory_bar(function, 0, address) && address == 0x280000000ull);
    assert(!pci::assigned_memory_bar(function, 1, address));
    assert(pci::assigned_memory_bar(function, 2, address) && address == 0x94000000);
    function.bars[3] = 0x201;
    function.bars[5] = 4;
    assert(!pci::assigned_memory_bar(function, 3, address));
    assert(!pci::assigned_memory_bar(function, 4, address));
    assert(!pci::assigned_memory_bar(function, 5, address));

    // Two controllers of the same class can implement MSI at different
    // offsets. Driver handoff consumes the offsets published per function.
    Fabric usb;
    for (unsigned slot = 1; slot <= 2; ++slot) {
        auto& cfg = usb.add(0, slot, 0);
        put(cfg, 8, 0x0c033000, 4);
        cfg[6] = 0x10;
        cfg[0x34] = 0x40 * slot;
        cfg[cfg[0x34]] = 5;
    }
    assert(scan(usb) == Error::none && inventory.count == 2);
    assert(inventory.functions[0].capabilities[pci::msi] == 0x40);
    assert(inventory.functions[1].capabilities[pci::msi] == 0x80);

    struct RetryingFabric : Fabric {
        unsigned retries = 3;
        unsigned waits = 0;
    } retry;

    retry.add(0, 0, 0);
    pci::Config retry_config{
        &retry,
        [](void* ctx, pci::Address a, uint16_t off, unsigned width, uint32_t& id) {
            auto& fabric = *static_cast<RetryingFabric*>(ctx);
            if (!a.device && !off && fabric.retries) {
                --fabric.retries;
                id = 0xffff0001;
                return true;
            }
            return Fabric::read(&fabric, a, off, width, id);
        },
        4096, nullptr,
        [](void* ctx, unsigned delay) {
            auto& fabric = *static_cast<RetryingFabric*>(ctx);
            assert(delay == (1u << fabric.waits++));
            return true;
        }};
    const pci::Root retry_root{0, 0, 0};
    assert(pci::discover(retry_config, &retry_root, 1, inventory) == Error::none);
    assert(retry.waits == 3 && inventory.count == 1 && inventory.functions[0].vendor == 0x8086);
    retry.waits = 0;
    retry.retries = 100;
    assert(pci::discover(retry_config, &retry_root, 1, inventory) == Error::inaccessible);
    assert(retry.waits == 16 && !inventory.count);

    Fabric soc;
    soc.bridge(0, 8, 16, 16);
    soc.add(16, 0, 3);
    soc.add(16, 0, 4);
    assert(scan(soc) == Error::none && inventory.count == 1);
    auto& display = soc.add(16, 0, 0);
    assert(scan(soc) == Error::none && inventory.count == 2);
    display[0xe] = 0x80;
    assert(scan(soc) == Error::none && inventory.count == 4);
    assert(inventory.functions[2].address.function == 3 && inventory.functions[3].parent == 0);

    Fabric f;
    f.add(0, 0, 0);
    f.add(0, 4, 0, 0x80);
    f.add(0, 4, 7);
    f.bridge(0, 1, 32, 63);
    f.bridge(32, 1, 33, 40);
    auto& c = f.add(33, 0, 0);
    c[6] = 0x10;
    c[0x34] = 0x40;
    c[0x40] = 0x10;
    put(c, 0x100, 0x1201000d, 4); // ACS -> ARI
    put(c, 0x120, 0x0001000e, 4);
    assert(scan(f) == Error::none && inventory.count == 6);
    const auto& endpoint = inventory.functions[5];
    assert(endpoint.address.bus == 33 && endpoint.parent == 4);
    assert(endpoint.capabilities[pci::pcie] == 0x40);
    assert(endpoint.capabilities[pci::acs] == 0x100 && endpoint.capabilities[pci::ari] == 0x120);
    assert(endpoint.diagnostic_only);
    assert(scan(f, 256) == Error::none && !inventory.functions[5].capabilities[pci::acs]);
    put(c, 0x120, 0x1001000e, 4);
    assert(scan(f) == Error::malformed); // Extended cycle.
    put(c, 0x120, 0x0001000e, 4);
    c[0x41] = 0x60;
    c[0x60] = 5;
    c[0x61] = 0x70;
    c[0x70] = 5;
    assert(scan(f) == Error::none);
    assert(inventory.functions[5].ambiguous_capabilities & (1u << pci::msi));
    assert(!inventory.functions[5].capabilities[pci::msi]);
    c[0x41] = 0x40;
    assert(scan(f) == Error::malformed); // Conventional cycle.
    c[0x41] = 0x42;
    assert(scan(f) == Error::malformed); // Misaligned pointer.
    c[0x41] = 0;
    c[0x34] = 0xfc;
    c[0xfc] = 0x11;
    assert(scan(f) == Error::malformed); // Truncated MSI-X.
    c[0x34] = 0x40;
    f.bridge(0, 2, 40, 64);
    assert(scan(f) == Error::topology); // Sibling overlap.
    f.functions.erase(Fabric::key({0, 0, 2, 0}));
    f.bridge(32, 1, 33, 64);
    assert(scan(f) == Error::topology); // Escapes parent range.
    f.bridge(32, 1, 32, 40);
    assert(scan(f) == Error::topology); // Cycle.
    f.bridge(32, 1, 0, 0);
    assert(scan(f) == Error::none && inventory.count == 5); // Unconfigured bridge.
    f.fail = true;
    assert(scan(f) == Error::inaccessible);
    f.fail = false;
    const pci::Root overlapping[]{{0, 0, 32}, {0, 32, 255}};
    assert(pci::discover({&f, Fabric::read, 4096}, overlapping, 2, inventory) == Error::topology);
    assert(!inventory.count);
    Fabric full;
    full.bridge(0, 0, 1, 255);
    for (unsigned bus = 1; bus <= 3; ++bus) {
        for (unsigned device = 0; device < 32; ++device) {
            for (unsigned fn = 0; fn < 8; ++fn) {
                full.add(bus, device, fn, 0x80);
            }
        }
        if (bus < 3) {
            full.bridge(bus, 31, bus + 1, 255);
        }
    }
    assert(scan(full) == Error::none && inventory.count > 512);

    Fabric deep;
    for (unsigned bus = 0; bus < 255; ++bus)
        deep.bridge(bus, 0, bus + 1, 255);
    deep.add(255, 0, 0);
    assert(scan(deep) == Error::none && inventory.count == 256);
    for (size_t i = 1; i < inventory.count; ++i)
        assert(inventory.functions[i].address.bus == i && inventory.functions[i].parent == i - 1);
}

static void routing_tests() {
    using namespace pci;
    acpi::Ecam windows[] = {
        {0x100000000ull, 7, 32, 63},
        {0x200000000ull, 7, 64, 95},
        {0x300000000ull, 9, 32, 63},
    };
    assert(valid_ecam_layout(windows, 3));
    assert(ecam_for_bus(windows, 3, 7, 32) == windows);
    assert(ecam_for_bus(windows, 3, 7, 63) == windows);
    assert(ecam_for_bus(windows, 3, 7, 64) == windows + 1);
    assert(ecam_for_bus(windows, 3, 9, 32) == windows + 2);
    assert(!ecam_for_bus(windows, 3, 0, 32));
    assert(!ecam_for_bus(windows, 3, 7, 96));
    uint64_t begin, end, address;
    assert(ecam_bounds(windows[0], begin, end));
    assert(begin == 0x102000000ull && end == 0x104000000ull);
    assert(ecam_address(windows[0], {7, 32, 0, 0}, 0, 4, address) && address == begin);
    windows[1].first_bus = 63;
    assert(!valid_ecam_layout(windows, 3));
    assert(!ecam_for_bus(windows, 3, 7, 63));
    windows[1].first_bus = 64;
    windows[2].base = windows[0].base;
    assert(!valid_ecam_layout(windows, 3)); // Physical alias across segments.
    windows[2].base = 0xfffffffffff00000ull;
    assert(!valid_ecam_layout(windows, 3));
    windows[2].base = 0x300000001ull;
    assert(!valid_ecam_layout(windows, 3));
    assert(valid_ecam_layout(nullptr, 0));
    assert(!valid_ecam_layout(nullptr, 1));
}

static pci::Discovery snapshot;

static void publication_tests() {
    using namespace pci;
    Fabric f;
    f.bridge(32, 0, 33, 63, 7);
    auto& pcie = f.add(33, 0, 0, 0, 7);
    pcie[6] = 0x10;
    pcie[0x34] = 0x40;
    pcie[0x40] = 0x10;
    // This malformed extended chain must never be read on a 256-byte route.
    put(pcie, 0x100, 0x1001000d, 4);
    f.bridge(96, 0, 97, 127, 9);
    f.add(97, 0, 0, 0, 9);
    const Root roots[]{{7, 32, 63}, {9, 96, 127}, {11, 0, 15}};
    Config config{&f, Fabric::read, 4096, [](void*, Address a) -> uint16_t {
                      return a.segment == 11 ? 0 : a.bus == 33 ? 256 : 4096;
                  }};
    const auto before = f.functions;
    discover_roots(config, roots, 3, snapshot, inventory);
    assert(snapshot.state == DiscoveryState::partial && snapshot.inventory.count == 4);
    assert(snapshot.roots[0].state == DiscoveryState::complete);
    assert(snapshot.roots[1].first == 2 && snapshot.roots[1].count == 2);
    assert(snapshot.inventory.functions[3].parent == 2); // Rebased parent index.
    assert(snapshot.roots[2].state == DiscoveryState::unsupported);
    discover_roots(config, roots, 2, snapshot, inventory);
    assert(snapshot.state == DiscoveryState::complete);
    f.fail_segment = 9;
    discover_roots(config, roots, 2, snapshot, inventory);
    assert(snapshot.state == DiscoveryState::partial && snapshot.inventory.count == 2);
    assert(snapshot.roots[1].state == DiscoveryState::failed);
    assert(snapshot.roots[1].error == Error::inaccessible && snapshot.roots[1].count == 0);
    f.fail_segment = -1;
    config.size = [](void*, Address) -> uint16_t { return 4096; };
    discover_roots(config, roots, 2, snapshot, inventory);
    assert(snapshot.state == DiscoveryState::partial && snapshot.inventory.count == 2);
    assert(snapshot.roots[0].error == Error::malformed); // Root rollback, next root survives.
    assert(snapshot.inventory.functions[1].parent == 0);
    const size_t reads = f.reads;
    const Root overlap[]{{9, 32, 63}, {9, 63, 127}};
    discover_roots(config, overlap, 2, snapshot, inventory);
    assert(snapshot.state == DiscoveryState::failed && !snapshot.inventory.count);
    assert(f.reads == reads); // Reject ambiguous roots before touching configuration.
    discover_roots(config, nullptr, 0, snapshot, inventory);
    assert(snapshot.state == DiscoveryState::unavailable);
    assert(before == f.functions);
}

static void publication_limit_tests() {
    using namespace pci;
    Fabric f;
    for (unsigned segment = 1; segment <= 3; ++segment) {
        for (unsigned dev = 0; dev < 32; ++dev) {
            for (unsigned fn = 0; fn < 8; ++fn) {
                f.add(32, dev, fn, 0x80, segment);
            }
        }
    }
    const Root roots[]{{1, 32, 32}, {2, 32, 32}, {3, 32, 32}};
    discover_roots({&f, Fabric::read, 4096}, roots, 3, snapshot, inventory);
    assert(snapshot.state == DiscoveryState::complete && snapshot.inventory.count == 768);
    assert(snapshot.roots[0].count == 256 && snapshot.roots[1].count == 256);
    assert(snapshot.roots[2].state == DiscoveryState::complete && snapshot.roots[2].count == 256);
    Root sparse[33];
    for (unsigned i = 0; i < 33; ++i)
        sparse[i] = {uint16_t(100 + i), 32, 32};
    assert(discover({&f, Fabric::read, 4096}, sparse, 33, inventory) == Error::none);
    const auto last = sparse[32];
    sparse[32] = sparse[0];
    const auto before = f.reads;
    assert(discover({&f, Fabric::read, 4096}, sparse, 33, inventory) == Error::topology);
    assert(f.reads == before);
    sparse[32] = last;
    discover_roots({&f, Fabric::read, 4096}, sparse, 33, snapshot, inventory);
    assert(snapshot.state == DiscoveryState::complete && snapshot.count == 33);
    assert(snapshot.roots[32].root.segment == 132 && !snapshot.inventory.count);
    // Discovery publishes firmware order even if validation sorts by address.
    const Root shuffled[]{{2, 32, 32}, {1, 128, 255}, {1, 0, 127}};
    assert(discover({&f, Fabric::read, 4096}, shuffled, 3, inventory) == Error::none);
    assert(inventory.count == 256 && inventory.functions[0].address.segment == 2);
}

static void bootstrap_bar_tests() {
    using namespace pci;
    Function f{};
    f.bars[0] = 0xfe000004;
    f.capabilities[msix] = 0xc0;
    static Inventory peers;
    assert(peers.functions.ensure(2));
    peers.count = 2;
    peers.functions[0] = f;
    auto& bridge = peers.functions[1];
    bridge.header = 1;
    bridge.bars[0] = 0xfe001004;
    assert(!exclusive_bar_start(peers, 0, 0, 0xfe000000, 8192));
    bridge.bars[1] = 1;
    assert(exclusive_bar_start(peers, 0, 0, 0xfe000000, 8192));
    assert(!exclusive_bar_start(peers, 1, 1, 0x100000000, 4096));
    auto& display = peers.functions[0];
    display.class_revision = 0x03000001;
    display.command = 6;
    display.bars[0] |= 8;
    assert(firmware_display_aperture(peers, 0, 0xfe000000, 8294400));
    assert(!firmware_display_aperture(peers, 0, 0xfe001000, 8294400));
    assert(firmware_display_in_bar(peers, 0, 0, 16u << 20, 0xfe001000, 8294400));
    assert(!firmware_display_in_bar(peers, 0, 0, 8u << 20, 0xfe020000, 8294400));
    bridge.bars[1] = 0;
    assert(!firmware_display_aperture(peers, 0, 0xfe000000, 8294400));
    uint32_t regs[]{0x70011, 0xfe000, 0xff000};
    Config config{regs,
                  [](void* ctx, Address, uint16_t at, unsigned width, uint32_t& value) {
                      if (width != 4 || at < 0xc0 || at > 0xc8 || (at & 3))
                          return false;
                      value = static_cast<uint32_t*>(ctx)[(at - 0xc0) / 4];
                      return true;
                  },
                  256};
    uint64_t bytes;
    assert(bootstrap_bar_span(config, f, 0, 4096, bytes) && bytes == 1u << 20);
    regs[1] = 0x2000;
    regs[2] = 0x2080;
    assert(bootstrap_bar_span(config, f, 0, 4096, bytes) && bytes == 16384);
    regs[2] = 0x2078;
    assert(!bootstrap_bar_span(config, f, 0, 4096, bytes)); // PBA overlaps last vector.
    regs[2] = 0x2081;
    assert(!bootstrap_bar_span(config, f, 0, 4096, bytes)); // Upper DWORD is not a BAR.
    regs[2] = 0x2080;
    f.bars[0] += 4096;
    assert(!bootstrap_bar_span(config, f, 0, 4096, bytes)); // Misaligned for advertised offsets.
    f.capabilities[msix] = 0;
    assert(bootstrap_bar_span(config, f, 0, 4096, bytes) && bytes == 4096);
}

int main() {
    bootstrap_bar_tests();
    publication_limit_tests();
    publication_tests();
    routing_tests();
    firmware_tests();
    pci_tests();
    std::puts("PCI firmware, read-only configuration and bounded topology tests passed");
}
