// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/loader_object.hpp>
#include <tunix/tls_layout.hpp>
#include <tunix/checked_copy.h>

namespace tunix::loader {
// Private native interpreter/libc handoff. Static images publish zero. The
// interpreter retains ownership of startup objects for the process lifetime.
constexpr uintptr_t auxiliary = 0x54550003;
static_assert(auxiliary != tls::auxiliary && auxiliary != TU_AT_CHECKED_COPY_V1);
constexpr unsigned startup_capacity = 16;

struct HandoffHeader {
    uint32_t version, bytes, count, reserved;
};

struct Handoff {
    HandoffHeader header{1, sizeof(Handoff), 0, 0};
    Object objects[startup_capacity]{};
};

static_assert(offsetof(Handoff, objects) == sizeof(HandoffHeader));

constexpr uint32_t sized_handoff = 2;

inline bool handoff_size(size_t count, size_t& bytes) {
    if (count > (UINT32_MAX - sizeof(HandoffHeader)) / sizeof(Object))
        return false;
    bytes = sizeof(HandoffHeader) + count * sizeof(Object);
    return true;
}

inline const Object* handoff_objects(const HandoffHeader* graph) {
    if (!graph || graph->reserved || !graph->count)
        return nullptr;
    if (graph->version == 1) {
        if (graph->bytes != sizeof(Handoff) || graph->count > startup_capacity)
            return nullptr;
    } else {
        size_t bytes;
        if (graph->version != sized_handoff || !handoff_size(graph->count, bytes) ||
            graph->bytes != bytes)
            return nullptr;
    }
    return reinterpret_cast<const Object*>(uintptr_t(graph) + sizeof(*graph));
}
}
