#pragma once
#include <stdint.h>
#include <stddef.h>

namespace tunix::tls {
// Native auxv handoff, shared by static startup and the interpreter. Templates
// and this descriptor are immutable for the lifetime of the startup graph.
constexpr uintptr_t auxiliary = 0x54550001;
constexpr uint32_t version = 1;
constexpr unsigned max_modules = 16;
constexpr size_t max_extent = max_modules * (65536 + 4096);

struct Module {
    uintptr_t initializer;
    size_t initialized, zero, alignment, offset;
    uint32_t id, reserved;
};

struct Layout {
    uint32_t version, bytes, count, reserved;
    size_t extent;
    uintptr_t bootstrap;
    size_t bootstrap_bytes;
    Module modules[max_modules];
};

inline bool valid(const Layout& l) {
    if (l.version != version || l.bytes != sizeof(Layout) || l.count > max_modules ||
        l.extent > max_extent || l.reserved)
        return false;
    size_t previous = 0;
    for (unsigned i = 0; i < l.count; ++i) {
        const auto& m = l.modules[i];
        if (!m.id || m.id > max_modules || m.reserved || !m.alignment || m.alignment > 4096 ||
            (m.alignment & (m.alignment - 1)) || m.initialized > 65536 ||
            m.zero > 65536 - m.initialized || m.offset > l.extent || m.offset % m.alignment ||
            m.offset < previous || m.initialized + m.zero > m.offset - previous ||
            (m.initialized && (!m.initializer || m.initialized > UINTPTR_MAX - m.initializer)))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (l.modules[j].id == m.id)
                return false;
        previous = m.offset;
    }
    return true;
}
}
