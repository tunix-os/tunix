// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stddef.h>
#include <kernel/fw_cfg.hpp>

namespace kernel::firmware {
namespace {
bool profile(FwCfg io, const char* name, size_t name_bytes, const char* expected, size_t bytes) {
    if (!io.select || !io.read) {
        return false;
    }
    io.select(io.context, 0); // FW_CFG_SIGNATURE, independent of the file directory.
    constexpr char signature[]{'Q', 'E', 'M', 'U'};
    for (char c : signature) {
        if (io.read(io.context) != c) {
            return false;
        }
    }
    auto big = [&](unsigned bytes) {
        uint32_t value = 0;
        while (bytes--) {
            value = (value << 8) | io.read(io.context);
        }
        return value;
    };
    // FW_CFG_FILE_DIR is a big-endian count followed by 64-byte records:
    // size, selector, reserved, and a 56-byte NUL-terminated filename.
    io.select(io.context, 0x19);
    const auto count = big(4);
    // QEMU assigns consecutive file selectors below the write-channel flag.
    // Stream every encodable entry, including those after the requested file
    // so a duplicate cannot authorize a handoff.
    constexpr unsigned first_file = 0x20, end_file = 0x4000;
    if (count > end_file - first_file) {
        return false;
    }
    uint16_t selected = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto size = big(4), selector = big(2), reserved = big(2);
        // Compare through the terminator so a matching prefix grants nothing.
        bool matches = true;
        for (unsigned j = 0; j < 56; ++j) {
            const auto byte = io.read(io.context);
            if (j < name_bytes && byte != name[j]) {
                matches = false;
            }
        }
        if (!matches) {
            continue;
        }
        if (selected || size != bytes || reserved || selector < first_file ||
            selector >= end_file) {
            return false;
        }
        selected = selector;
    }
    if (!selected) {
        return false;
    }
    io.select(io.context, selected);
    for (unsigned i = 0; i < bytes; ++i) {
        if (io.read(io.context) != expected[i]) {
            return false;
        }
    }
    return true;
}
}

bool q35_iommu_profile(FwCfg io) {
    constexpr char name[] = "opt/tunix/iommu", value[] = "q35-isolated-v1";
    return profile(io, name, sizeof(name), value, sizeof(value) - 1);
}

bool q35_allocation_profile(FwCfg io) {
    constexpr char name[] = "opt/tunix/pci-allocation", value[] = "segment1-edu-v1";
    return profile(io, name, sizeof(name), value, sizeof(value) - 1);
}

unsigned nvme_test_mode(FwCfg io) {
    constexpr char name[] = "opt/tunix/nvme-test";
    if (profile(io, name, sizeof(name), "io-error", 8))
        return 1;
    if (profile(io, name, sizeof(name), "timeout", 7))
        return 2;
    if (profile(io, name, sizeof(name), "dma-fault", 9))
        return 3;
    if (profile(io, name, sizeof(name), "command-fault", 13))
        return 4;
    if (profile(io, name, sizeof(name), "flush-error", 11))
        return 5;
    if (profile(io, name, sizeof(name), "bad-completion", 14))
        return 6;
    if (profile(io, name, sizeof(name), "overflow", 8))
        return 7;
    return 0;
}

unsigned ahci_test_mode(FwCfg io) {
    constexpr char name[] = "opt/tunix/ahci-test";
    if (profile(io, name, sizeof(name), "io-error", 8))
        return 1;
    if (profile(io, name, sizeof(name), "timeout", 7))
        return 2;
    if (profile(io, name, sizeof(name), "iommu-fault", 11))
        return 3;
    if (profile(io, name, sizeof(name), "requester-fault", 15))
        return 4;
    if (profile(io, name, sizeof(name), "flush-error", 11))
        return 5;
    if (profile(io, name, sizeof(name), "partitions", 10))
        return 6;
    if (profile(io, name, sizeof(name), "fat32", 5))
        return 7;
    if (profile(io, name, sizeof(name), "ext2", 4))
        return 8;
    return 0;
}

}
