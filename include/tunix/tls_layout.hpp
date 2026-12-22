// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

namespace tunix::tls {
// Native auxv handoff, shared by static startup and the interpreter. Templates
// and this descriptor are immutable for the lifetime of the startup graph.
constexpr uintptr_t auxiliary = 0x54550001;
constexpr uint32_t version = 1;
constexpr uint32_t sized_version = 2;
constexpr unsigned legacy_modules = 16;

inline bool aligned_size(size_t bytes, size_t alignment, size_t& result) {
    if (!alignment || (alignment & (alignment - 1)) || bytes > SIZE_MAX - (alignment - 1))
        return false;
    result = (bytes + alignment - 1) & ~(alignment - 1);
    return true;
}

inline bool page_storage(size_t bytes, size_t extra, size_t& result) {
    return extra <= SIZE_MAX - bytes && aligned_size(bytes + extra, 4096, result);
}

/** Reserve enough room to place an aligned thread pointer inside a page-aligned
 * mapping. Extra space for over-alignment remains demand paged. */
struct Area {
    size_t before{}, bytes{}, alignment{};

    bool prepare(size_t prefix, size_t suffix, size_t required_alignment) {
        if (!required_alignment || (required_alignment & (required_alignment - 1)))
            return false;
        alignment = required_alignment < 4096 ? 4096 : required_alignment;
        const auto slack = alignment - 4096;
        if (!aligned_size(prefix, 4096, before) || !page_storage(before, suffix, bytes) ||
            slack > SIZE_MAX - bytes)
            return false;
        bytes += slack;
        return true;
    }

    uintptr_t pointer(uintptr_t base) const {
        // The successful mapping includes alignment slack at this address.
        return (base + before + alignment - 1) & ~(alignment - 1);
    }
};

struct Module {
    uintptr_t initializer;
    size_t initialized, zero, alignment, offset;
    uint32_t id, reserved;
};

struct LayoutHeader {
    uint32_t version, bytes, count, reserved;
    size_t extent;
    uintptr_t bootstrap;
    size_t bootstrap_bytes;
};

// The kernel's bootstrap descriptor and existing installed binaries use V1.
// V2 carries exactly count Module records immediately after the same header.
struct Layout {
    LayoutHeader header;
    Module modules[legacy_modules];
};

static_assert(offsetof(Layout, modules) == sizeof(LayoutHeader));

inline bool descriptor_size(size_t count, size_t& result) {
    if (count > (UINT32_MAX - sizeof(LayoutHeader)) / sizeof(Module))
        return false;
    result = sizeof(LayoutHeader) + count * sizeof(Module);
    return true;
}

inline const Module* modules(const LayoutHeader& header) {
    return reinterpret_cast<const Module*>(uintptr_t(&header) + sizeof(header));
}

inline bool valid(const LayoutHeader& l) {
    size_t rounded;
    if (!page_storage(l.extent, 4096, rounded) || l.reserved)
        return false;
    if (l.version == version) {
        if (l.bytes != sizeof(Layout) || l.count > legacy_modules)
            return false;
    } else if (l.version != sized_version || !descriptor_size(l.count, rounded) || l.bytes != rounded)
        return false;

    const auto* records = modules(l);
    size_t previous = 0;
    uint32_t previous_id = 0;
    for (unsigned i = 0; i < l.count; ++i) {
        const auto& m = records[i];
        if (m.id <= previous_id || (l.version == version && m.id > legacy_modules) ||
            m.reserved || !m.alignment ||
            (m.alignment & (m.alignment - 1)) || m.offset > l.extent || m.offset % m.alignment ||
            m.offset < previous || m.initialized > m.offset - previous ||
            m.zero > m.offset - previous - m.initialized ||
            (m.initialized && (!m.initializer || m.initialized > UINTPTR_MAX - m.initializer)))
            return false;
        previous = m.offset;
        previous_id = m.id;
    }
    return true;
}

inline const Module* find(const LayoutHeader& layout, uint64_t id) {
    const auto* records = modules(layout);
    size_t low = 0, high = layout.count;
    while (low < high) {
        const auto mid = low + (high - low) / 2;
        if (records[mid].id < id)
            low = mid + 1;
        else
            high = mid;
    }
    return low < layout.count && records[low].id == id ? &records[low] : nullptr;
}
}
