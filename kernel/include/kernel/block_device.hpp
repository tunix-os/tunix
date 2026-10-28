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

class WriteOwner;

struct Io {
    const Device* device = nullptr;
    Ticket ticket{};

private:
    bool mutation_ = false;
    uint64_t owner_epoch_ = 0;
    friend Error submit(const Device&, const Request&, const void*, Io&, const WriteOwner*);
    friend bool release(Io);
};

// Single boot writer. Device identities are never reused, even after failure.
// Registered objects are immutable; backend state has its own synchronization.
const Device* register_device(Geometry, void*, Operations);
size_t device_count();
const Device* device(size_t);

// Owner is trusted kernel authority, never a userspace token. Hold it through
// final request/cache retirement. Close failure retains the original owner.
class WriteOwner {
public:
    constexpr WriteOwner() = default;
    WriteOwner(const WriteOwner&) = delete;
    WriteOwner& operator=(const WriteOwner&) = delete;

    uint64_t epoch() const {
        return epoch_;
    }

private:
    const Device* device_ = nullptr;
    uint64_t epoch_ = 0;
    friend bool acquire_write(const Device&, WriteOwner&);
    friend bool release_write(WriteOwner&);
    friend Error submit(const Device&, const Request&, const void*, Io&, const WriteOwner*);
};

bool acquire_write(const Device&, WriteOwner&);
bool release_write(WriteOwner&);
Error submit(const Device&, const Request&, const void* write_data, Io&,
             const WriteOwner* = nullptr);
bool cancel(Io);
Error wait(Io, void* read_data = nullptr, size_t capacity = 0);
bool release(Io);

// Trusted cache/filesystem admission. These leases pin the entire medium against
// writes/flushes; they do not acquire a DMA grant or partition ownership. Balance
// only successful acquisitions. Mutation charges survive until request release.
bool acquire_read(const Device&);
bool release_read(const Device&);
}
