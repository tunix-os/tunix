#include <kernel/fw_cfg.hpp>

namespace kernel::firmware {
bool q35_iommu_profile(FwCfg io) {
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
    constexpr char name[] = "opt/tunix/iommu";
    constexpr char profile[] = "q35-isolated-v1";
    // FW_CFG_FILE_DIR is a big-endian count followed by 64-byte records:
    // size, selector, reserved, and a 56-byte NUL-terminated filename.
    io.select(io.context, 0x19);
    const auto count = big(4);
    if (count > 256) {
        return false;
    }
    uint16_t selected = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto size = big(4), selector = big(2), reserved = big(2);
        // Compare through the terminator so a matching prefix grants nothing.
        bool matches = true;
        for (unsigned j = 0; j < 56; ++j) {
            const auto byte = io.read(io.context);
            if (j < sizeof(name) && byte != name[j]) {
                matches = false;
            }
        }
        if (!matches) {
            continue;
        }
        if (selected || size != sizeof(profile) - 1 || reserved || selector < 0x20 ||
            selector >= 0x4000) {
            return false;
        }
        selected = selector;
    }
    if (!selected) {
        return false;
    }
    io.select(io.context, selected);
    for (unsigned i = 0; i < sizeof(profile) - 1; ++i) {
        if (io.read(io.context) != profile[i]) {
            return false;
        }
    }
    return true;
}
}
