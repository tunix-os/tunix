// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fw_cfg.hpp>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <map>
#include <vector>
#include <cstring>

using Bytes = std::vector<uint8_t>;

struct Fixture {
    std::map<uint16_t, Bytes> files;
    uint16_t selected = 0;
    size_t offset = 0, reads = 0;

    static void select(void* p, uint16_t key) {
        auto& f = *static_cast<Fixture*>(p);
        f.selected = key;
        f.offset = 0;
    }

    static uint8_t read(void* p) {
        auto& f = *static_cast<Fixture*>(p);
        ++f.reads;
        auto& bytes = f.files[f.selected];
        return f.offset < bytes.size() ? bytes[f.offset++] : 0;
    }

    bool accepted() {
        return kernel::firmware::q35_iommu_profile({this, select, read});
    }
};

void big(Bytes& bytes, uint32_t value, unsigned n) {
    while (n--) {
        bytes.push_back(value >> (n * 8));
    }
}

Fixture valid() {
    Fixture f;
    f.files[0] = {'Q', 'E', 'M', 'U'};
    auto& directory = f.files[0x19];
    big(directory, 1, 4);
    big(directory, sizeof("q35-isolated-v1") - 1, 4);
    big(directory, 0x31, 2);
    big(directory, 0, 2);
    directory.resize(68);
    std::memcpy(directory.data() + 12, "opt/tunix/iommu", sizeof("opt/tunix/iommu"));
    const char profile[] = "q35-isolated-v1";
    f.files[0x31] = Bytes(profile, profile + sizeof(profile) - 1);
    return f;
}

int main() {
    auto f = valid();
    assert(f.accepted());
    assert(f.selected == 0x31); // Selector comes from the big-endian directory.
    f = valid();
    f.files[0][0] = 0xff;
    assert(!f.accepted() && f.reads == 1);
    f = valid();
    auto& large = f.files[0x19];
    Bytes target(large.begin() + 4, large.end());
    target[4] = 2; // The 513th file has selector 0x220.
    target[5] = 0x20;
    large.clear();
    big(large, 513, 4);
    for (unsigned i = 0; i < 512; ++i) {
        big(large, 0, 4);
        big(large, 0x20 + i, 2);
        big(large, 0, 2);
        char name[56]{};
        std::snprintf(name, sizeof(name), "opt/test/%u", i);
        large.insert(large.end(), name, name + sizeof(name));
    }
    large.insert(large.end(), target.begin(), target.end());
    f.files[0x220] = f.files[0x31];
    assert(f.accepted() && f.selected == 0x220);
    f = valid();
    f.files[0x19][1] = 1; // More files than encodable selectors.
    assert(!f.accepted() && f.reads == 8);
    for (unsigned byte : {7u, 8u, 10u, 12u, 26u}) {
        f = valid();
        f.files[0x19][byte] ^= 0x80;
        assert(!f.accepted()); // Wrong size, selector, reserved bits or name.
    }
    f = valid();
    f.files[0x31].back() = '2';
    assert(!f.accepted()); // An unknown handoff contract grants nothing.
    f = valid();
    f.files[0x31].resize(5);
    assert(!f.accepted());
    f = valid();
    auto duplicate = f.files[0x19];
    f.files[0x19][3] = 2;
    f.files[0x19].insert(f.files[0x19].end(), duplicate.begin() + 4, duplicate.end());
    assert(!f.accepted());
    f = valid();
    f.files[0x19][3] = 0;
    assert(!f.accepted());
    assert(!kernel::firmware::q35_iommu_profile({nullptr, nullptr, nullptr}));
    f = valid();
    auto& allocation_directory = f.files[0x19];
    std::memset(allocation_directory.data() + 12, 0, 56);
    std::memcpy(allocation_directory.data() + 12, "opt/tunix/pci-allocation",
                sizeof("opt/tunix/pci-allocation"));
    const char allocation[] = "segment1-edu-v1";
    static_assert(sizeof(allocation) == sizeof("q35-isolated-v1"));
    f.files[0x31] = Bytes(allocation, allocation + sizeof(allocation) - 1);
    assert(!f.accepted());
    assert(kernel::firmware::q35_allocation_profile({&f, Fixture::select, Fixture::read}));
    f.files[0x31].back() = '2';
    assert(!kernel::firmware::q35_allocation_profile({&f, Fixture::select, Fixture::read}));
    const char* modes[] = {"io-error",    "timeout",    "iommu-fault", "requester-fault",
                           "flush-error", "partitions", "fat32",       "ext2"};
    for (unsigned i = 0; i < 8; ++i) {
        f = valid();
        auto& dir = f.files[0x19];
        std::memset(dir.data() + 12, 0, 56);
        std::memcpy(dir.data() + 12, "opt/tunix/ahci-test", sizeof("opt/tunix/ahci-test"));
        dir[7] = std::strlen(modes[i]);
        f.files[0x31] = Bytes(modes[i], modes[i] + std::strlen(modes[i]));
        assert(kernel::firmware::ahci_test_mode({&f, Fixture::select, Fixture::read}) == i + 1);
        assert(!f.accepted()); // Test selection never authorizes platform takeover.
        f.files[0x31].back() = 'X';
        assert(!kernel::firmware::ahci_test_mode({&f, Fixture::select, Fixture::read}));
    }
    std::puts("PASS: bounded fw_cfg profile, byte order, duplication and refusal");
}
