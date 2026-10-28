#pragma once
#include <kernel/block.hpp>

namespace kernel::block {
constexpr size_t max_devices = 16;

// Boot-owned devices, no hotplug or raw userspace authority. Backends own staging
// and DMA pins; a submitted write is a snapshot of the kernel source buffer.
// Tickets cannot be released while a backend still needs their backing. A wait
// returning uncertain is deliberately not proof that release will succeed.
struct Operations {
    Error (*submit)(void*, const Request&, const void*, Ticket&);
    bool (*cancel)(void*, Ticket);
    Error (*wait)(void*, Ticket, void*, size_t);
    bool (*release)(void*, Ticket);
};

struct Device {
    Geometry geometry;
    void* context;
    Operations operations;
};

struct Io {
    const Device* device = nullptr;
    Ticket ticket{};

private:
    bool mutation_ = false;
    friend Error submit(const Device&, const Request&, const void*, Io&);
    friend bool release(Io);
};

// Single boot writer. Device identities are never reused, even after failure.
// Registered objects are immutable; backend state has its own synchronization.
const Device* register_device(Geometry, void*, Operations);
size_t device_count();
const Device* device(size_t);
Error submit(const Device&, const Request&, const void* write_data, Io&);
bool cancel(Io);
Error wait(Io, void* read_data = nullptr, size_t capacity = 0);
bool release(Io);

// Trusted cache/filesystem admission. These leases pin the entire medium against
// writes/flushes; they do not acquire a DMA grant or partition ownership. Balance
// only successful acquisitions. Mutation charges survive until request release.
bool acquire_read(const Device&);
bool release_read(const Device&);
}
