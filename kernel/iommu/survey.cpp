// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/iommu_survey.hpp>

namespace kernel::iommu {
bool survey_intel(RegisterReader reader, IntelSnapshot& output) {
    if (!reader.read)
        return false;
    IntelSnapshot s;
    auto read32 = [&](unsigned offset, uint32_t& result) {
        uint64_t value;
        if (!reader.read(reader.context, offset, 4, value) || value > UINT32_MAX)
            return false;
        result = uint32_t(value);
        return true;
    };
    auto read64 = [&](unsigned offset, uint64_t& result) {
        return reader.read(reader.context, offset, 8, result);
    };
    if (!read32(0, s.version) || !s.version || s.version == UINT32_MAX ||
        !read64(8, s.capability) || !s.capability || s.capability == UINT64_MAX ||
        !read64(0x10, s.extended) || s.extended == UINT64_MAX || !read32(0x1c, s.status) ||
        !read64(0x20, s.root) || !read32(0x34, s.fault_status))
        return false;
    // Optional registers are read only when their capabilities advertise them.
    if ((s.extended & 2) && !read64(0x90, s.queue))
        return false;
    if ((s.extended & 8) && !read64(0xb8, s.interrupts))
        return false;
    uint32_t status;
    uint64_t root, queue = 0, interrupts = 0;
    if (!read32(0x1c, status) || !read64(0x20, root) ||
        ((s.extended & 2) && !read64(0x90, queue)) ||
        ((s.extended & 8) && !read64(0xb8, interrupts)) || status != s.status || root != s.root ||
        queue != s.queue || interrupts != s.interrupts)
        return false;
    output = s;
    return true;
}

}
