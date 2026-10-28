#include <kernel/block_device.hpp>

namespace kernel::block {
namespace {
constinit Device devices[max_devices]{};

struct alignas(64) Admission {
    MediaGate gate;
};

constinit Admission admission[max_devices]{};
size_t count;

bool registered(const Device* object) {
    for (size_t i = 0; i < device_count(); ++i)
        if (object == devices + i)
            return true;
    return false;
}
}

const Device* register_device(Geometry geometry, void* context, Operations operations) {
    const auto index = device_count();
    if (index == max_devices || !operations.submit || !operations.cancel || !operations.wait ||
        !operations.release ||
        validate(geometry, {Operation::read, 0, 1, geometry.sector_bytes}) != Error::none)
        return nullptr;
    devices[index] = {geometry, context, operations};
    __atomic_store_n(&count, index + 1, __ATOMIC_RELEASE);
    return devices + index;
}

size_t device_count() {
    return __atomic_load_n(&count, __ATOMIC_ACQUIRE);
}

const Device* device(size_t index) {
    return index < device_count() ? devices + index : nullptr;
}

Error submit(const Device& device, const Request& request, const void* data, Io& output) {
    if (!registered(&device))
        return Error::invalid;
    const auto error = validate(device.geometry, request);
    if (error != Error::none)
        return error;
    if (request.operation == Operation::write && !data)
        return Error::invalid;
    auto& gate = admission[&device - devices].gate;
    const bool mutation = request.operation != Operation::read;
    if (mutation && !gate.begin_mutation())
        return Error::busy;
    Ticket ticket;
    const auto result = device.operations.submit(device.context, request, data, ticket);
    if (result == Error::none) {
        output.device = &device;
        output.ticket = ticket;
        output.mutation_ = mutation;
    } else if (mutation) {
        gate.end_mutation(); // Failed submission never acquired a live handle.
    }
    return result;
}

bool cancel(Io io) {
    return registered(io.device) && io.device->operations.cancel(io.device->context, io.ticket);
}

Error wait(Io io, void* output, size_t capacity) {
    return registered(io.device)
               ? io.device->operations.wait(io.device->context, io.ticket, output, capacity)
               : Error::invalid;
}

bool release(Io io) {
    if (!registered(io.device) || !io.device->operations.release(io.device->context, io.ticket))
        return false;
    return !io.mutation_ || admission[io.device - devices].gate.end_mutation();
}

bool acquire_read(const Device& device) {
    return registered(&device) && admission[&device - devices].gate.acquire_read();
}

bool release_read(const Device& device) {
    return registered(&device) && admission[&device - devices].gate.release_read();
}
}
