#pragma once
#include <kernel/device_contract.hpp>

namespace kernel::acpi {
// Copied discovery metadata only. Neither a root nor a window grants access.
// Firmware initialization, _OSC ownership and resource claims are separate gates.
enum class ResourceSpace : uint8_t { memory, io, bus };

struct RootWindow {
    device::Range range;
    ResourceSpace space;
    // Keep memory cacheability/range semantics distinct from writable status.
    uint8_t writable, caching, range_type;
    bool producer;
};

struct NamespaceRoot {
    static constexpr size_t max_windows = 64;
    char path[128];
    RootWindow windows[max_windows];
    size_t window_count;
    uint32_t status; // Copied _STA, never treated as ownership/initialization evidence.
    uint16_t segment;
    uint8_t first_bus, last_bus;
};

struct NamespaceRoots {
    static constexpr size_t capacity = 32;
    NamespaceRoot roots[capacity];
    size_t count;
};

// Boot continuation only, after SMP/clock/workers. Runs AML in an ordinary
// schedulable thread and publishes all-or-nothing. Discovery-only releases the
// interpreter; ACPI_RUNTIME retains it until reboot after successful discovery.
bool discover_namespace();
const NamespaceRoots& namespace_roots();
}
