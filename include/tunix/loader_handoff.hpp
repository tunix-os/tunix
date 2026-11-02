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

struct Handoff {
    uint32_t version = 1, bytes = sizeof(Handoff), count = 0, reserved = 0;
    Object objects[startup_capacity]{};
};
}
